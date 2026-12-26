#pragma once

#include <atomic>
#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "psa/crypto.h"

#include "boards/board_init.hpp"
#include "features/net/mdns_name.hpp"
#include "guard_rules.h"
#if defined(CONFIG_APP_ENABLE_WIFI)
    #include "features/wifi/wifi_manager.hpp"
#endif
#if defined(CONFIG_APP_ENABLE_ETHERNET)
    #include "features/ethernet/ethernet_manager.hpp"
#endif

// Access control of the web server. Every route is registered through Feature::Web::add_route()
// (web_server.hpp), which puts entry() in front of the handler (check_websocket() in front of the
// WebSocket handshake). The checks, in this order (the rules themselves: guard_rules.h):
//
//  1. Host   - /api, /ws, /mcp: the request must name this device: the address its connection
//              ends at, or the mDNS host name alone or with a home network suffix. Else 403
//              {"error":"host"}. Stops DNS rebinding (a foreign name pointed at this device).
//  2. Origin - every request other than GET, and /ws: an Origin header must be this device's own
//              page ("<scheme>://<Host>"). Else 403 {"error":"origin"}. Stops pages of other
//              sites. Tools without a browser send no Origin and pass.
//  3. Login  - only when a password is set (off by default): /api/* except /api/auth*, and /ws,
//              need the session cookie. Else 401 {"error":"login"}. /mcp needs only its bearer
//              token. The web files stay public.
//  4. Hotspot - over a hotspot without password: /api/update*, /api/crash/dump and
//              /api/auth/password answer 403 {"error":"hotspot"}.
//
// The password is kept in NVS (namespace "auth") as 16 bytes salt + PBKDF2-HMAC-SHA256; sessions
// live in RAM. Nothing here logs a password, a hash or a session.
namespace Feature::Web::Guard {

using Handler = esp_err_t (*)(httpd_req_t *);

namespace detail {

constexpr const char *TAG = "WebGuard";
constexpr const char *kNamespace = "auth";
constexpr const char *kKey = "pw";
constexpr const char *kCookie = "esynth";
constexpr uint32_t kIterations = 4096;
constexpr size_t kSessions = 6;
constexpr size_t kMinPassword = 8, kMaxPassword = 64;
constexpr size_t kMaxDrainBytes = 64 * 1024; // a refused request with more body than this is cut off

struct Stored { // the NVS blob
    uint32_t iterations;
    uint8_t salt[16];
    uint8_t hash[32];
};

struct Session {
    bool active;
    uint8_t token[16];
    int64_t used_us;
};

// Inline variables: one copy for the whole program, whichever source file asks.
inline Stored s_stored{};
inline std::atomic<bool> s_password_set{false};
inline Session s_sessions[kSessions]{};
inline SemaphoreHandle_t s_lock = nullptr;
inline uint32_t s_failures = 0;
inline int64_t s_next_attempt_us = 0;
inline httpd_handle_t s_server = nullptr;

struct Lock {
    Lock() { if (s_lock != nullptr) xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { if (s_lock != nullptr) xSemaphoreGive(s_lock); }
    Lock(const Lock &) = delete;
};

// PBKDF2-HMAC-SHA256 with one output block (RFC 8018, 5.2): T = U1 ^ U2 ^ ... ^ Uc,
// U1 = HMAC(password, salt || 00 00 00 01), Un = HMAC(password, Un-1).
inline bool derive(const char *password, const uint8_t (&salt)[16], uint32_t iterations, uint8_t (&out)[32]) {
    const size_t length = strlen(password);
    if (length == 0 || iterations == 0 || psa_crypto_init() != PSA_SUCCESS) return false;
    const psa_algorithm_t algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_key_attributes_t attributes = psa_key_attributes_init();
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, algorithm);
    mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attributes, reinterpret_cast<const uint8_t *>(password), length, &key) != PSA_SUCCESS) return false;

    uint8_t first[sizeof(salt) + 4], previous[32], next[32];
    memcpy(first, salt, sizeof(salt));
    first[16] = 0;
    first[17] = 0;
    first[18] = 0;
    first[19] = 1; // block number 1, big endian
    size_t mac_length = 0;
    bool ok = psa_mac_compute(key, algorithm, first, sizeof(first), previous, sizeof(previous), &mac_length) == PSA_SUCCESS &&
              mac_length == sizeof(previous);
    memcpy(out, previous, sizeof(out));
    for (uint32_t i = 1; ok && i < iterations; ++i) {
        ok = psa_mac_compute(key, algorithm, previous, sizeof(previous), next, sizeof(next), &mac_length) == PSA_SUCCESS &&
             mac_length == sizeof(next);
        memcpy(previous, next, sizeof(previous));
        for (size_t b = 0; b < sizeof(out); ++b) out[b] ^= next[b];
    }
    psa_destroy_key(key);
    return ok;
}

// Caller holds the lock.
inline bool password_matches(const char *password) {
    uint8_t hash[32] = {};
    const size_t length = strlen(password);
    if (length < kMinPassword || length > kMaxPassword) return false;
    if (!derive(password, s_stored.salt, s_stored.iterations, hash)) return false;
    return rules::equal_constant_time(hash, s_stored.hash, sizeof(hash));
}

// Caller holds the lock. "" removes the password.
inline esp_err_t store_password(const char *password) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    Stored stored{};
    if (password[0] == '\0') {
        err = nvs_erase_key(nvs, kKey);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else {
        stored.iterations = kIterations;
        esp_fill_random(stored.salt, sizeof(stored.salt));
        err = derive(password, stored.salt, stored.iterations, stored.hash) ? nvs_set_blob(nvs, kKey, &stored, sizeof(stored))
                                                                            : ESP_FAIL;
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) return err;
    s_stored = stored;
    s_password_set.store(password[0] != '\0');
    memset(s_sessions, 0, sizeof(s_sessions)); // every session ends
    s_failures = 0;
    s_next_attempt_us = 0;
    return ESP_OK;
}

// Caller holds the lock. Returns the new session's cookie value (32 hex digits).
inline void open_session(char (&cookie)[33]) {
    Session *slot = &s_sessions[0];
    for (Session &session : s_sessions) {
        if (!session.active) {
            slot = &session;
            break;
        }
        if (session.used_us < slot->used_us) slot = &session; // all in use: the one unused longest goes
    }
    slot->active = true;
    slot->used_us = esp_timer_get_time();
    esp_fill_random(slot->token, sizeof(slot->token));
    rules::to_hex(slot->token, sizeof(slot->token), cookie);
}

// The session token a request carries, false without one.
__attribute__((noinline)) inline bool request_token(httpd_req_t *req, uint8_t (&token)[16]) {
    const size_t length = httpd_req_get_hdr_value_len(req, "Cookie");
    if (length == 0 || length > 1024) return false;
    auto *header = static_cast<char *>(heap_caps_malloc(length + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (header == nullptr) return false;
    char value[40] = {};
    const bool found = httpd_req_get_hdr_value_str(req, "Cookie", header, length + 1) == ESP_OK &&
                       rules::cookie_value(header, kCookie, value, sizeof(value)) && rules::from_hex(value, token, sizeof(token));
    heap_caps_free(header);
    return found;
}

// Address of one end of the request's connection: as text, and as IPv4 number (0 for IPv6).
__attribute__((noinline)) inline bool socket_address(httpd_req_t *req, bool peer, uint32_t &v4, char *text, size_t text_size) {
    v4 = 0;
    text[0] = '\0';
    const int fd = httpd_req_to_sockfd(req);
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    auto *address = reinterpret_cast<sockaddr *>(&storage);
    if ((peer ? getpeername(fd, address, &length) : getsockname(fd, address, &length)) != 0) return false;
    if (address->sa_family == AF_INET) {
        v4 = reinterpret_cast<sockaddr_in *>(address)->sin_addr.s_addr;
    }
#if LWIP_IPV6
    else if (address->sa_family == AF_INET6) {
        const in6_addr &v6 = reinterpret_cast<sockaddr_in6 *>(address)->sin6_addr;
        // The server listens on IPv6 too: an IPv4 client arrives as ::ffff:a.b.c.d.
        if (v6.un.u32_addr[0] == 0 && v6.un.u32_addr[1] == 0 && v6.un.u32_addr[2] == PP_HTONL(0x0000FFFFUL)) {
            v4 = v6.un.u32_addr[3];
        } else {
            return inet_ntop(AF_INET6, &v6, text, static_cast<socklen_t>(text_size)) != nullptr;
        }
    }
#endif
    if (v4 == 0) return false;
    in_addr ip{};
    ip.s_addr = v4;
    return inet_ntop(AF_INET, &ip, text, static_cast<socklen_t>(text_size)) != nullptr;
}

// The device's network name: the one mDNS really uses ("espressynth-2" if the wanted one was taken).
inline void own_hostname(char *out, size_t out_size) {
    char name[MDNS_NAME_BUF_LEN] = {};
    if (Feature::Net::detail::s_ready && mdns_hostname_get(name) == ESP_OK && name[0] != '\0') {
        snprintf(out, out_size, "%s", name);
    } else {
        Feature::Net::make_hostname(synth::deviceSettings().name, out, out_size);
    }
}

inline esp_err_t reply(httpd_req_t *req, const char *status, const char *json) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

// Refuses a request. The server reads a short body to its end, so that the browser gets the answer;
// a long one (an upload) is not worth the time of the only server task and is cut off.
inline esp_err_t deny(httpd_req_t *req, const char *status, const char *error) {
    char json[48];
    snprintf(json, sizeof(json), "{\"error\":\"%s\"}", error);
    reply(req, status, json);
    return req->content_len > kMaxDrainBytes ? ESP_FAIL : ESP_OK;
}

// Closes every WebSocket: the editors reconnect and pass the handshake check again.
inline void drop_websockets() {
    if (s_server == nullptr) return;
    int clients[16]; // must cover the server's max_open_sockets (web_server.hpp)
    size_t count = sizeof(clients) / sizeof(clients[0]);
    if (httpd_get_client_list(s_server, &count, clients) != ESP_OK) return;
    for (size_t i = 0; i < count; ++i)
        if (httpd_ws_get_fd_info(s_server, clients[i]) == HTTPD_WS_CLIENT_WEBSOCKET) httpd_sess_trigger_close(s_server, clients[i]);
}

// A small JSON object from the request body; nullptr if there is none. The caller deletes it.
inline cJSON *read_json(httpd_req_t *req) {
    char body[384];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) return nullptr;
    size_t received = 0;
    while (received < req->content_len) {
        const int got = httpd_req_recv(req, body + received, req->content_len - received);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (got <= 0) return nullptr;
        received += static_cast<size_t>(got);
    }
    cJSON *root = cJSON_ParseWithLength(body, received);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return nullptr;
    }
    return root;
}

inline const char *text_of(const cJSON *root, const char *key) {
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, key));
    return value != nullptr ? value : "";
}

// Caller holds the lock. True if a password may be tried now; counts a wrong one with wrong().
inline bool attempt_allowed(uint32_t &wait_s) {
    const int64_t wait_us = s_next_attempt_us - esp_timer_get_time();
    wait_s = wait_us > 0 ? static_cast<uint32_t>((wait_us + 999999) / 1000000) : 0;
    return wait_us <= 0;
}

inline void wrong_attempt() {
    if (s_failures < 1000) ++s_failures;
    s_next_attempt_us = esp_timer_get_time() + static_cast<int64_t>(rules::login_delay_ms(s_failures)) * 1000;
}

inline esp_err_t too_many_attempts(httpd_req_t *req, uint32_t wait_s) {
    char seconds[12], json[64];
    snprintf(seconds, sizeof(seconds), "%u", static_cast<unsigned>(wait_s));
    snprintf(json, sizeof(json), "{\"error\":\"wait\",\"retryAfter\":%u}", static_cast<unsigned>(wait_s));
    httpd_resp_set_hdr(req, "Retry-After", seconds);
    return reply(req, "429 Too Many Requests", json);
}

inline void set_cookie(httpd_req_t *req, char *buffer, size_t size, const char *value) {
    if (value != nullptr) snprintf(buffer, size, "%s=%s; HttpOnly; SameSite=Strict; Path=/", kCookie, value);
    else snprintf(buffer, size, "%s=; Max-Age=0; HttpOnly; SameSite=Strict; Path=/", kCookie);
    httpd_resp_set_hdr(req, "Set-Cookie", buffer); // the server keeps the pointer until the response is sent
}

} // namespace detail

/** @brief True if a device password is set. From any task. */
inline bool password_set() {
    return detail::s_password_set.load();
}

/** @brief Removes the device password and ends all sessions (reset from the display or the console). From any task. */
inline esp_err_t clear_password() {
    const detail::Lock lock;
    return detail::store_password("");
}

/** @brief True if the request carries the cookie of a session that is open. */
inline bool session_ok(httpd_req_t *req) {
    uint8_t token[16];
    if (!password_set() || !detail::request_token(req, token)) return false;
    const detail::Lock lock;
    bool found = false;
    for (detail::Session &session : detail::s_sessions) { // no early exit: every slot is compared
        const bool same = rules::equal_constant_time(session.token, token, sizeof(token));
        if (session.active && same) {
            session.used_us = esp_timer_get_time();
            found = true;
        }
    }
    return found;
}

/** @brief Rule 1: the request names this device. */
__attribute__((noinline)) inline bool host_ok(httpd_req_t *req) {
    char header[96] = {}, local[48] = {}, hostname[MDNS_NAME_BUF_LEN] = {};
    if (httpd_req_get_hdr_value_str(req, "Host", header, sizeof(header)) != ESP_OK) return false;
    uint32_t v4 = 0;
    detail::socket_address(req, false, v4, local, sizeof(local));
    detail::own_hostname(hostname, sizeof(hostname));
    const char *const addresses[] = {local};
    return rules::host_allowed(header, addresses, 1, hostname);
}

/** @brief Rule 2: no Origin (not a browser), or the device's own page. */
__attribute__((noinline)) inline bool origin_ok(httpd_req_t *req) {
    if (httpd_req_get_hdr_value_len(req, "Origin") == 0) return true;
    char origin[128] = {}, host[96] = {};
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
    return rules::origin_allowed(origin, host);
}

/**
 * @brief True if the request may have come over the hotspot while that has no password. Only a
 *        client that is plainly on the Wi-Fi or Ethernet network of the device - its address on that
 *        subnet, the connection ending at that interface - counts as not on the hotspot.
 */
__attribute__((noinline)) inline bool over_open_hotspot(httpd_req_t *req) {
#if defined(CONFIG_APP_ENABLE_WIFI)
    if (!Feature::WiFi::hotspot_open()) return false;
    uint32_t local = 0, peer = 0;
    char text[48];
    if (!detail::socket_address(req, false, local, text, sizeof(text)) || !detail::socket_address(req, true, peer, text, sizeof(text)) ||
        local == 0 || peer == 0)
        return true;
    const auto same_network = [&](const esp_netif_ip_info_t &info) {
        return info.ip.addr != 0 && info.ip.addr == local && ((peer ^ local) & info.netmask.addr) == 0;
    };
    const esp_netif_ip_info_t hotspot = Feature::WiFi::hotspot_ip();
    if (local == hotspot.ip.addr || ((peer ^ hotspot.ip.addr) & hotspot.netmask.addr) == 0) return true;
    esp_netif_ip_info_t info{};
    if (Feature::WiFi::is_connected() && Feature::WiFi::get_ip_info(info) == ESP_OK && same_network(info)) return false;
#if defined(CONFIG_APP_ENABLE_ETHERNET)
    info = {};
    if (Feature::Ethernet::get_ip_info(info) == ESP_OK && same_network(info)) return false;
#endif
    return true;
#else
    (void)req;
    return false;
#endif
}

/** @brief In front of every route except /ws. The real handler is in user_ctx. */
inline esp_err_t entry(httpd_req_t *req) {
    const auto handler = reinterpret_cast<Handler>(req->user_ctx);
    const rules::Area area = rules::area_of(req->uri);
    if (area != rules::Area::Static) {
        if (!host_ok(req)) return detail::deny(req, "403 Forbidden", "host");
        if (req->method != HTTP_GET && !origin_ok(req)) return detail::deny(req, "403 Forbidden", "origin");
        if (area == rules::Area::Api && password_set() && !session_ok(req)) return detail::deny(req, "401 Unauthorized", "login");
        if (rules::closed_over_open_hotspot(req->uri) && over_open_hotspot(req)) return detail::deny(req, "403 Forbidden", "hotspot");
    }
    return handler(req);
}

/** @brief Before the WebSocket handshake: the same rules; a refused client gets no WebSocket. */
inline esp_err_t check_websocket(httpd_req_t *req) {
    const char *error = !host_ok(req) ? "host" : !origin_ok(req) ? "origin" : password_set() && !session_ok(req) ? "login" : nullptr;
    if (error == nullptr) return ESP_OK;
    char json[48];
    snprintf(json, sizeof(json), "{\"error\":\"%s\"}", error);
    detail::reply(req, strcmp(error, "login") == 0 ? "401 Unauthorized" : "403 Forbidden", json);
    return ESP_FAIL;
}

// ---- /api/auth ----

/** GET /api/auth -> {"required":bool,"loggedIn":bool,"hotspot":bool}. "hotspot": rule 4 applies to this client. */
inline esp_err_t auth_get_handler(httpd_req_t *req) {
    char json[80];
    snprintf(json, sizeof(json), "{\"required\":%s,\"loggedIn\":%s,\"hotspot\":%s}", password_set() ? "true" : "false",
             session_ok(req) ? "true" : "false", over_open_hotspot(req) ? "true" : "false");
    return detail::reply(req, "200 OK", json);
}

/** POST /api/auth/login {"password"} -> 200 + session cookie | 401 | 429 */
inline esp_err_t login_handler(httpd_req_t *req) {
    cJSON *root = detail::read_json(req);
    if (root == nullptr) return detail::reply(req, "400 Bad Request", "{\"error\":\"request\"}");
    char cookie[33] = "", header[96];
    uint32_t wait_s = 0;
    const char *status = "200 OK", *json = "{\"ok\":true}";
    bool throttled = false;
    {
        const detail::Lock lock;
        if (!password_set()) {
            // nothing to log in to
        } else if (!detail::attempt_allowed(wait_s)) {
            throttled = true;
        } else if (!detail::password_matches(detail::text_of(root, "password"))) {
            detail::wrong_attempt();
            status = "401 Unauthorized";
            json = "{\"error\":\"password\"}";
        } else {
            detail::s_failures = 0;
            detail::s_next_attempt_us = 0;
            detail::open_session(cookie);
        }
    }
    cJSON_Delete(root); // holds the password
    if (throttled) return detail::too_many_attempts(req, wait_s);
    if (cookie[0] != '\0') detail::set_cookie(req, header, sizeof(header), cookie);
    return detail::reply(req, status, json);
}

/** POST /api/auth/logout: ends the session of this browser. */
inline esp_err_t logout_handler(httpd_req_t *req) {
    uint8_t token[16];
    if (detail::request_token(req, token)) {
        const detail::Lock lock;
        for (detail::Session &session : detail::s_sessions)
            if (session.active && rules::equal_constant_time(session.token, token, sizeof(token))) session = {};
    }
    char header[96];
    detail::set_cookie(req, header, sizeof(header), nullptr);
    if (password_set()) detail::drop_websockets();
    return detail::reply(req, "200 OK", "{\"ok\":true}");
}

/**
 * POST /api/auth/password {"current","new"} -> 200 | 401 | 400 | 429. "new": "" removes the password,
 * otherwise 8..64 characters. "current" is needed once a password is set. All sessions end; this
 * browser gets a new one.
 */
inline esp_err_t password_handler(httpd_req_t *req) {
    cJSON *root = detail::read_json(req);
    if (root == nullptr) return detail::reply(req, "400 Bad Request", "{\"error\":\"request\"}");
    const char *wanted = detail::text_of(root, "new");
    const size_t length = strlen(wanted);
    char cookie[33] = "", header[96];
    uint32_t wait_s = 0;
    const char *status = "200 OK", *json = "{\"ok\":true}";
    bool throttled = false;
    {
        const detail::Lock lock;
        if (password_set() && !detail::attempt_allowed(wait_s)) {
            throttled = true;
        } else if (password_set() && !detail::password_matches(detail::text_of(root, "current"))) {
            detail::wrong_attempt();
            status = "401 Unauthorized";
            json = "{\"error\":\"password\"}";
        } else if (length != 0 && (length < detail::kMinPassword || length > detail::kMaxPassword)) {
            status = "400 Bad Request";
            json = "{\"error\":\"length\"}";
        } else if (detail::store_password(wanted) != ESP_OK) {
            status = "500 Internal Server Error";
            json = "{\"error\":\"storage\"}";
        } else if (length != 0) {
            detail::open_session(cookie);
        }
    }
    cJSON_Delete(root); // holds the passwords
    if (throttled) return detail::too_many_attempts(req, wait_s);
    if (strcmp(status, "200 OK") == 0) {
        detail::set_cookie(req, header, sizeof(header), cookie[0] != '\0' ? cookie : nullptr);
        detail::drop_websockets();
    }
    return detail::reply(req, status, json);
}

/** @brief Once, before the first route is registered: reads the stored password. */
inline void init(httpd_handle_t server) {
    detail::s_server = server;
    if (detail::s_lock == nullptr) detail::s_lock = xSemaphoreCreateMutex();
    if (psa_crypto_init() != PSA_SUCCESS) ESP_LOGE(detail::TAG, "Crypto unavailable: no login possible");
    Board::init_nvs();
    nvs_handle_t nvs;
    const esp_err_t err = nvs_open(detail::kNamespace, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        detail::Stored stored{};
        size_t size = sizeof(stored);
        if (nvs_get_blob(nvs, detail::kKey, &stored, &size) == ESP_OK && size == sizeof(stored) && stored.iterations != 0) {
            detail::s_stored = stored;
            detail::s_password_set.store(true);
        }
        nvs_close(nvs);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(detail::TAG, "Password storage unavailable: %s", esp_err_to_name(err));
    }
    ESP_LOGI(detail::TAG, "Access control ready, password %s", password_set() ? "set" : "not set");
}

} // namespace Feature::Web::Guard
