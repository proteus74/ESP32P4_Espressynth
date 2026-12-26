#pragma once

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "mdns.h"

#include "audio/engine/DeviceSettings.h"
#include "hostname.h"

/// The device answers to "<device name>.local" on Wi-Fi, its own access point and Ethernet, and announces its web page.
namespace Feature::Net {

namespace detail {
inline bool s_ready = false;
inline char s_wanted[32] = {};
} // namespace detail

/** @brief Takes over the device name; at once, without a restart. */
inline void update_name() {
    if (!detail::s_ready) return;
    char hostname[sizeof(detail::s_wanted)];
    make_hostname(synth::deviceSettings().name, hostname, sizeof(hostname));
    if (strcmp(hostname, detail::s_wanted) == 0) return;
    snprintf(detail::s_wanted, sizeof(detail::s_wanted), "%s", hostname);
    const char *title = synth::deviceSettings().name;
    esp_err_t err = mdns_hostname_set(hostname);
    if (err == ESP_OK) err = mdns_instance_name_set(title[0] != '\0' ? title : "Espressynth");
    if (err != ESP_OK) ESP_LOGW("FeatureNet", "Network name not set: %s", esp_err_to_name(err));
}

/** @brief Call once, after esp_netif_init(), the event loop and the device settings, before the network comes up. */
inline void init() {
    const esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW("FeatureNet", "mDNS unavailable: %s", esp_err_to_name(err));
        return;
    }
    detail::s_ready = true;
    update_name();
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
}

/** @brief The name that really applies ("espressynth-2.local" if another device has the wanted one), "" = none. */
inline void address(char *out, size_t out_size) {
    out[0] = '\0';
    char hostname[MDNS_NAME_BUF_LEN] = {};
    if (detail::s_ready && mdns_hostname_get(hostname) == ESP_OK && hostname[0] != '\0')
        snprintf(out, out_size, "%s.local", hostname);
}

} // namespace Feature::Net
