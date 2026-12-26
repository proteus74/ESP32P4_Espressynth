#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <atomic>
#include "app_core.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "ble_midi_parser.hpp"
#include "ble_profile.hpp"

// BLE-MIDI ("MIDI over Bluetooth Low Energy", Apple's widely-adopted spec) central: connects
// to wireless MIDI keyboards/controllers that expose the standard BLE-MIDI GATT service.
namespace Feature::BLE::MIDI {
inline std::atomic<uint32_t> connection_generation{0};
inline uint32_t connection_sequence() { return connection_generation.load(std::memory_order_acquire); }

constexpr uint8_t kPeripheralSlot = 4; // the device that connected to this one (ble_midi_peripheral.hpp)

struct Event {
    uint16_t conn_handle;
    uint8_t status;     // 0: the connection is gone or messages of it were lost - what its device holds has to end
    uint8_t data1;
    uint8_t data2;
    uint8_t channel;    // 0-15, decoded from status & 0x0f
    uint8_t slot;       // which connection: 0..3 for the devices this one connected to, or kPeripheralSlot
    int64_t us;         // when it was played (esp_timer time), from the timestamps of its packet
};

using EventCallback = void (*)(const Event& event);

} // namespace Feature::BLE::MIDI

namespace Feature::BLE {

namespace {
constexpr const char* MIDI_TAG = "BLEMIDI";

// BLE-MIDI service/characteristic 128-bit UUIDs (fixed by the spec). Named variables rather
// than inline BLE_UUID128_DECLARE(): that macro takes the address of a compound literal, which
// is an rvalue in C++ (unlike C) and can't have its address taken directly.
// 03B80E5A-EDE8-4B33-A751-6CE34EC4C700
const ble_uuid128_t MIDI_SVC_UUID_T = BLE_UUID128_INIT(
    0x00, 0xc7, 0xc4, 0x4e, 0xe3, 0x6c, 0x51, 0xa7, 0x33, 0x4b, 0xe8, 0xed, 0x5a, 0x0e, 0xb8, 0x03);
// 7772E5DB-3868-4112-A1A9-F2669D106BF3
const ble_uuid128_t MIDI_CHR_IO_UUID_T = BLE_UUID128_INIT(
    0xf3, 0x6b, 0x10, 0x9d, 0x66, 0xf2, 0xa9, 0xa1, 0x12, 0x41, 0x68, 0x38, 0xdb, 0xe5, 0x72, 0x77);
const ble_uuid16_t CCCD_UUID_T = BLE_UUID16_INIT(BLE_GATT_DSC_CLT_CFG_UUID16);

constexpr int MAX_MIDI_CONNECTIONS = 4;
static_assert(Feature::BLE::MIDI::kPeripheralSlot == MAX_MIDI_CONNECTIONS);

struct midi_connection_t {
    uint16_t conn_handle = 0xffff; // 0xffff = free slot
    uint16_t chr_handle = 0;
    MidiParser parser; // running status and system exclusive messages go on in the next packet
};
inline midi_connection_t midi_connections[MAX_MIDI_CONNECTIONS]{};
inline Feature::BLE::MIDI::EventCallback midi_callback = nullptr;

// From the NimBLE task to the relay task, in the order of arrival. status 0: the connection of `slot` is gone.
struct midi_relay_t {
    int64_t due_us;
    uint16_t conn_handle;
    uint8_t slot, status, data1, data2;
};
constexpr uint32_t MIDI_MAX_SPREAD_MS = 30; // more than that between two messages of one packet is not believed
inline QueueHandle_t midi_queue = nullptr;
inline std::atomic<uint8_t> midi_lost{0}; // slots whose messages or whose end did not fit into the queue

inline void midi_emit(const midi_relay_t& m) {
    if (midi_callback == nullptr) return;
    midi_callback({m.conn_handle, m.status, m.data1, m.data2, static_cast<uint8_t>(m.status & 0x0f), m.slot, m.due_us});
}

// Hands the messages on at the time they are due. The NimBLE task only decodes and queues: what a message sets
// off in the synth must not hold up Bluetooth, and a chord that arrives in one packet keeps its spacing.
inline void midi_relay_task(void*) {
    midi_relay_t m{};
    while (xQueueReceive(midi_queue, &m, portMAX_DELAY) == pdTRUE) {
        const int64_t wait_us = m.due_us - esp_timer_get_time();
        if (wait_us >= 1000) vTaskDelay(pdMS_TO_TICKS(wait_us / 1000));
        midi_emit(m);
        // A note-off may be among what was lost. Once all that did arrive is through, the notes of those devices end.
        if (midi_lost.load(std::memory_order_relaxed) != 0 && uxQueueMessagesWaiting(midi_queue) == 0) {
            uint8_t lost = midi_lost.exchange(0);
            for (uint8_t slot = 0; lost != 0; ++slot, lost >>= 1) {
                if ((lost & 1) != 0) midi_emit({esp_timer_get_time(), 0xffff, slot, 0, 0, 0});
            }
        }
    }
}

inline void midi_queue_message(const midi_relay_t& m) {
    if (midi_queue == nullptr || xQueueSend(midi_queue, &m, 0) != pdTRUE) {
        midi_lost.fetch_or(static_cast<uint8_t>(1u << m.slot), std::memory_order_relaxed);
    }
}

// On the NimBLE task: decodes one packet. Its first message is due at once, the others as much later as their
// timestamps say - the sender collected them over one connection interval.
inline void midi_packet_received(uint16_t conn_handle, uint8_t slot, MidiParser& parser, const uint8_t* data,
                                 size_t length) {
    const int64_t now = esp_timer_get_time();
    bool first = true;
    uint16_t start = 0;
    parser.parse(data, length, [&](uint8_t status, uint8_t data1, uint8_t data2, uint16_t time) {
        if (first) start = time;
        first = false;
        const uint32_t later = static_cast<uint32_t>(time - start) & 0x1fff; // 13 bit, wraps
        midi_queue_message({now + (later <= MIDI_MAX_SPREAD_MS ? later * 1000 : 0), conn_handle, slot, status,
                            data1, data2});
    });
}

// Behind what the connection sent last, so that the relay task ends what its device still holds after that.
inline void midi_connection_gone(uint16_t conn_handle, uint8_t slot) {
    midi_queue_message({esp_timer_get_time(), conn_handle, slot, 0, 0, 0});
}

inline midi_connection_t* midi_find(uint16_t conn_handle) {
    for (auto& c : midi_connections) if (c.conn_handle == conn_handle) return &c;
    return nullptr;
}

inline midi_connection_t* midi_find_or_alloc(uint16_t conn_handle) {
    midi_connection_t* existing = midi_find(conn_handle);
    if (existing != nullptr) return existing;
    for (auto& c : midi_connections) {
        if (c.conn_handle == 0xffff) {
            c = midi_connection_t{};
            c.conn_handle = conn_handle;
            return &c;
        }
    }
    return nullptr;
}

inline bool midi_advertises_interest(const struct ble_hs_adv_fields& fields) {
    for (int i = 0; i < fields.num_uuids128; ++i) {
        if (ble_uuid_cmp(&fields.uuids128[i].u, &MIDI_SVC_UUID_T.u) == 0) return true;
    }
    return false;
}

inline void midi_on_peer_ready(const struct peer* p) {
    const struct peer_chr* chr = peer_chr_find_uuid(p, &MIDI_SVC_UUID_T.u, &MIDI_CHR_IO_UUID_T.u);
    if (chr == nullptr) return; // not a BLE-MIDI device

    midi_connection_t* conn = midi_find_or_alloc(p->conn_handle);
    if (conn == nullptr) {
        ESP_LOGW(MIDI_TAG, "Too many concurrent BLE-MIDI connections tracked");
        return;
    }
    conn->chr_handle = chr->chr.val_handle;

    const struct peer_dsc* cccd = peer_dsc_find_uuid(p, &MIDI_SVC_UUID_T.u, &MIDI_CHR_IO_UUID_T.u,
                                                      &CCCD_UUID_T.u);
    if (cccd == nullptr) {
        ESP_LOGW(MIDI_TAG, "BLE-MIDI characteristic has no CCCD, cannot subscribe; conn_handle=%u", p->conn_handle);
        return;
    }
    uint8_t value[2] = {1, 0};
    const int rc = ble_gattc_write_flat(p->conn_handle, cccd->dsc.handle, value, sizeof(value), nullptr, nullptr);
    if (rc != 0) {
        ESP_LOGW(MIDI_TAG, "Failed to subscribe to BLE-MIDI notifications; rc=%d", rc);
        return;
    }
    ESP_LOGI(MIDI_TAG, "BLE-MIDI device connected and subscribed; conn_handle=%u", p->conn_handle);
    Feature::BLE::MIDI::connection_generation.fetch_add(1, std::memory_order_release);

    // The default connection interval (30-50 ms) is heard as latency, and chords arrive in lumps: ask for
    // 11.25-15 ms, what BLE-MIDI devices are built for. A device that refuses keeps what it has.
    struct ble_gap_upd_params params{};
    params.itvl_min = 9;  // x 1.25 ms
    params.itvl_max = 12;
    params.latency = 0;
    params.supervision_timeout = 400; // x 10 ms
    const int update_rc = ble_gap_update_params(p->conn_handle, &params);
    if (update_rc != 0) ESP_LOGW(MIDI_TAG, "Short connection interval not set; rc=%d", update_rc);
    // Longer packets, so that a chord or a fast controller fits into one (the buffer in ble_manager.hpp has the
    // size of CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU).
    ble_gattc_exchange_mtu(p->conn_handle, nullptr, nullptr);
}

inline void midi_on_disconnected(uint16_t conn_handle) {
    midi_connection_t* conn = midi_find(conn_handle);
    if (conn == nullptr) return;
    midi_connection_gone(conn_handle, static_cast<uint8_t>(conn - midi_connections));
    *conn = midi_connection_t{};
}

inline void midi_on_notify(uint16_t conn_handle, uint16_t attr_handle, const uint8_t* data, uint16_t length) {
    midi_connection_t* conn = midi_find(conn_handle);
    if (conn == nullptr || attr_handle != conn->chr_handle) return;
    midi_packet_received(conn_handle, static_cast<uint8_t>(conn - midi_connections), conn->parser, data, length);
}
} // namespace

} // namespace Feature::BLE

namespace Feature::BLE::MIDI {

/**
 * @brief Register a callback invoked for every MIDI message received from a connected
 *        BLE-MIDI device. Pass nullptr to unregister. Only one callback is stored at a time.
 */
inline void set_callback(EventCallback callback) {
    Feature::BLE::midi_callback = callback;
}

/**
 * @brief True if a BLE-MIDI device is subscribed on the given connection.
 */
inline bool is_connected(uint16_t conn_handle) {
    const auto* conn = Feature::BLE::midi_find(conn_handle);
    return conn != nullptr && conn->chr_handle != 0;
}

/**
 * @brief Number of currently subscribed BLE-MIDI peers (0..MAX_MIDI_CONNECTIONS). Lets a
 *        status display (e.g. GET /api/midi/devices) show whether any BLE-MIDI peer is
 *        connected without the caller needing to already know a conn_handle.
 */
inline uint8_t connected_count() {
    uint8_t count = 0;
    for (const auto& c : Feature::BLE::midi_connections) {
        if (c.conn_handle != 0xffff && c.chr_handle != 0) ++count;
    }
    return count;
}

/**
 * @brief Send a MIDI channel message (e.g. {0x90, 0x3C, 0x7F} for Note On) to the BLE-MIDI
 *        device on the given connection. Returns ESP_ERR_INVALID_STATE if not connected/
 *        subscribed on that connection.
 */
inline esp_err_t send(uint16_t conn_handle, const uint8_t* bytes, size_t length) {
    if (bytes == nullptr || length == 0 || length > 3) return ESP_ERR_INVALID_ARG;
    const auto* conn = Feature::BLE::midi_find(conn_handle);
    if (conn == nullptr || conn->chr_handle == 0) return ESP_ERR_INVALID_STATE;

    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000) & 0x1fff; // 13-bit ms
    uint8_t packet[2 + 3];
    packet[0] = static_cast<uint8_t>(0x80 | ((now_ms >> 7) & 0x3f));
    packet[1] = static_cast<uint8_t>(0x80 | (now_ms & 0x7f));
    std::memcpy(&packet[2], bytes, length);

    const int rc = ble_gattc_write_no_rsp_flat(conn_handle, conn->chr_handle, packet,
                                                static_cast<uint16_t>(2 + length));
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

/** @brief Sends a message to every BLE-MIDI device this one connected to. */
inline void send_all(const uint8_t* bytes, size_t length) {
    for (const auto& c : Feature::BLE::midi_connections) {
        if (c.conn_handle != 0xffff && c.chr_handle != 0) send(c.conn_handle, bytes, length);
    }
}

} // namespace Feature::BLE::MIDI

extern "C" __attribute__((used)) void ble_midi_host_start() {
    using namespace Feature::BLE;
    ProfileHooks hooks{};
    hooks.name = "MIDI";
    hooks.advertises_interest = midi_advertises_interest;
    hooks.on_peer_ready = midi_on_peer_ready;
    hooks.on_disconnected = midi_on_disconnected;
    hooks.on_notify = midi_on_notify;
    register_profile(hooks);
    midi_queue = xQueueCreate(128, sizeof(midi_relay_t));
    // Sound data, so on the audio core like the USB MIDI task. 3072: the same path down to the synth as there.
    if (midi_queue == nullptr ||
        xTaskCreatePinnedToCore(midi_relay_task, "ble_midi_task", 3072, nullptr, 5, nullptr, App::AUDIO_CORE) != pdPASS) {
        ESP_LOGE(MIDI_TAG, "No memory for the BLE-MIDI relay: nothing will come in");
    }
    ESP_LOGI(MIDI_TAG, "BLE-MIDI host enabled (wireless MIDI keyboards / controllers)");
}
