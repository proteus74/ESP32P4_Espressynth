#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "sdkconfig.h"
#include "ble_midi_host.hpp"

#if defined(CONFIG_BT_NIMBLE_ROLE_PERIPHERAL) && defined(CONFIG_BT_NIMBLE_GATT_SERVER)
#include "host/ble_hs_mbuf.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#endif

// BLE-MIDI the other way round: this device advertises the MIDI service, and a tablet, phone or computer connects
// to it like to a wireless keyboard. Switched with Feature::Midi::kBlePeripheral ("blePeripheral").
//
// Needs the peripheral role of the NimBLE host: CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y and CONFIG_BT_NIMBLE_GATT_SERVER=y.
// Without them kAvailable is false and the functions do nothing. The controller on the co-processor has all roles.
// One device at a time; it is one of the CONFIG_BT_NIMBLE_MAX_CONNECTIONS connections.
namespace Feature::BLE::MidiPeripheral {

#if defined(CONFIG_BT_NIMBLE_ROLE_PERIPHERAL) && defined(CONFIG_BT_NIMBLE_GATT_SERVER)
constexpr bool kAvailable = true;

namespace detail {
constexpr const char* kTag = "BLEMIDI-P";
constexpr uint16_t kNoConnection = 0xffff;
inline std::atomic<bool> s_wanted{false};
inline std::atomic<uint16_t> s_conn{kNoConnection};
inline std::atomic<bool> s_subscribed{false};
inline uint16_t s_value_handle = 0;
inline MidiParser s_parser; // belongs to the NimBLE task
inline char s_name[30] = "Espressynth"; // what fits into a scan response
inline ble_gatt_chr_def s_characteristics[2] = {}; // the zeroed last entry ends the list
inline ble_gatt_svc_def s_services[2] = {};

int on_gap_event(struct ble_gap_event* event, void* arg);

inline void advertise() {
    if (!s_wanted.load() || !ble_hs_synced() || ble_gap_adv_active() || s_conn.load() != kNoConnection) return;
    uint8_t own_addr_type;
    if (ble_hs_id_infer_auto(0, &own_addr_type) != 0) return;
    // The service in the advertisement, as BLE-MIDI asks for: apps list only devices that show it there.
    struct ble_hs_adv_fields fields{};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &MIDI_SVC_UUID_T;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    struct ble_hs_adv_fields response{};
    response.name = reinterpret_cast<const uint8_t*>(s_name);
    response.name_len = static_cast<uint8_t>(std::strlen(s_name));
    response.name_is_complete = 1;
    if (rc == 0) rc = ble_gap_adv_rsp_set_fields(&response);
    struct ble_gap_adv_params params{};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (rc == 0) rc = ble_gap_adv_start(own_addr_type, nullptr, BLE_HS_FOREVER, &params, on_gap_event, nullptr);
    if (rc != 0) ESP_LOGW(kTag, "Advertising not started; rc=%d", rc);
}

inline int on_gap_event(struct ble_gap_event* event, void*) {
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            ESP_LOGI(kTag, "A device connected for MIDI; conn_handle=%u", event->connect.conn_handle);
            s_parser.reset();
            s_conn.store(event->connect.conn_handle);
        } else {
            advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(kTag, "The MIDI device left; reason=%d", event->disconnect.reason);
        midi_connection_gone(event->disconnect.conn.conn_handle, MIDI::kPeripheralSlot);
        s_subscribed.store(false);
        s_conn.store(kNoConnection);
        advertise();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_value_handle) {
            s_subscribed.store(event->subscribe.cur_notify != 0);
            // Like a controller that was plugged in: the values of the learned controls are sent again.
            if (event->subscribe.cur_notify != 0) MIDI::connection_generation.fetch_add(1, std::memory_order_release);
        }
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // Already bonded but the peer wants to pair again: drop the stale bond and retry.
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    default:
        return 0;
    }
}

// On the NimBLE task. A write is a BLE-MIDI packet; a read answers with no data, as the specification asks for.
inline int on_access(uint16_t conn_handle, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    static uint8_t buffer[CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU];
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return 0;
    const size_t length = OS_MBUF_PKTLEN(ctxt->om) < sizeof(buffer) ? OS_MBUF_PKTLEN(ctxt->om) : sizeof(buffer);
    if (os_mbuf_copydata(ctxt->om, 0, static_cast<int>(length), buffer) == 0) {
        midi_packet_received(conn_handle, MIDI::kPeripheralSlot, s_parser, buffer, length);
    }
    return 0;
}
} // namespace detail

/** @brief Registers the MIDI service. Call before the NimBLE host task starts. */
inline void init() {
    using namespace detail;
    s_characteristics[0].uuid = &MIDI_CHR_IO_UUID_T.u;
    s_characteristics[0].access_cb = on_access;
    s_characteristics[0].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY;
    s_characteristics[0].val_handle = &s_value_handle;
    s_services[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    s_services[0].uuid = &MIDI_SVC_UUID_T.u;
    s_services[0].characteristics = s_characteristics;
#if defined(CONFIG_BT_NIMBLE_GAP_SERVICE)
    ble_svc_gap_init();
    ble_svc_gap_device_name_set(s_name);
#endif
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) rc = ble_gatts_add_svcs(s_services);
    if (rc != 0) ESP_LOGE(kTag, "MIDI service not registered; rc=%d", rc);
}

/** @brief Call when the NimBLE host is ready (its sync callback). */
inline void on_sync() { detail::advertise(); }

/**
 * @brief The name other devices see, e.g. the device name. Longer names are cut. Takes effect with the next
 *        advertisement; call before init() to have it from the start.
 */
inline void set_name(const char* name) {
    if (name == nullptr || name[0] == '\0') return;
    strlcpy(detail::s_name, name, sizeof(detail::s_name));
#if defined(CONFIG_BT_NIMBLE_GAP_SERVICE)
    ble_svc_gap_device_name_set(detail::s_name);
#endif
}

/** @brief Visible and connectable for other devices, or not; off also ends a connection. From any task. */
inline void set_enabled(bool enabled) {
    using namespace detail;
    s_wanted.store(enabled);
    if (!ble_hs_synced()) return; // on_sync() starts it
    if (enabled) {
        advertise();
        return;
    }
    ble_gap_adv_stop();
    const uint16_t conn = s_conn.load();
    if (conn != kNoConnection) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

/** @brief True while a device is connected and listens. */
inline bool is_connected() { return detail::s_subscribed.load(std::memory_order_relaxed); }

/** @brief Sends one MIDI message to the connected device, if there is one. From any task. */
inline void send(const uint8_t* bytes, size_t length) {
    using namespace detail;
    const uint16_t conn = s_conn.load(std::memory_order_relaxed);
    if (conn == kNoConnection || !is_connected() || bytes == nullptr || length == 0 || length > 3) return;
    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000) & 0x1fff; // 13-bit ms
    uint8_t packet[2 + 3];
    packet[0] = static_cast<uint8_t>(0x80 | ((now_ms >> 7) & 0x3f));
    packet[1] = static_cast<uint8_t>(0x80 | (now_ms & 0x7f));
    std::memcpy(&packet[2], bytes, length);
    struct os_mbuf* om = ble_hs_mbuf_from_flat(packet, static_cast<uint16_t>(2 + length));
    if (om != nullptr) ble_gatts_notify_custom(conn, s_value_handle, om); // takes the buffer in every case
}

#else
constexpr bool kAvailable = false;
inline void init() {}
inline void on_sync() {}
inline void set_name(const char*) {}
inline void set_enabled(bool) {}
inline bool is_connected() { return false; }
inline void send(const uint8_t*, size_t) {}
#endif

} // namespace Feature::BLE::MidiPeripheral
