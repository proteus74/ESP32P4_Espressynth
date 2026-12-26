#pragma once

// The rules of the access control (guard.hpp) that need nothing from the device, so that
// tools/audio_engine_parity/web-guard-native.test.mjs can check them with the host compiler.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Feature::Web::rules {

inline char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

inline bool equal_ignore_case(const char *a, const char *b) {
    for (; *a != '\0' && *b != '\0'; ++a, ++b)
        if (lower(*a) != lower(*b)) return false;
    return *a == *b;
}

/// True if `uri` is `path` itself, with a query or with more path below it ("/api" matches "/api/x", not "/apix").
inline bool path_is(const char *uri, const char *path) {
    const size_t length = strlen(path);
    if (strncmp(uri, path, length) != 0) return false;
    return uri[length] == '\0' || uri[length] == '?' || uri[length] == '/';
}

enum class Area : uint8_t {
    Static, // the web files: public
    Api,    // /api/* and /ws: Host, Origin, password
    Auth,   // /api/auth*: Host and Origin, the password is what they are for
    Mcp,    // /mcp: Host, Origin and its own bearer token
};

inline Area area_of(const char *uri) {
    if (path_is(uri, "/mcp")) return Area::Mcp;
    if (path_is(uri, "/api/auth")) return Area::Auth;
    if (path_is(uri, "/api") || path_is(uri, "/ws")) return Area::Api;
    return Area::Static;
}

/// What nobody may do over a hotspot without password: install firmware, read memory dumps, set the device password.
inline bool closed_over_open_hotspot(const char *uri) {
    return path_is(uri, "/api/update") || path_is(uri, "/api/crash/dump") || path_is(uri, "/api/auth/password");
}

/// The host of a Host header in lower case: no port, no brackets and zone (IPv6), no final dot.
/// False for anything that is not a plain host name or address.
inline bool host_of(const char *header, char *out, size_t out_size) {
    if (header == nullptr || out_size == 0) return false;
    const char *begin = header;
    const char *end = nullptr;
    const char *rest = nullptr;
    if (*begin == '[') { // [IPv6]:port
        ++begin;
        end = strchr(begin, ']');
        if (end == nullptr) return false;
        rest = end + 1;
        if (const void *zone = memchr(begin, '%', static_cast<size_t>(end - begin))) end = static_cast<const char *>(zone);
    } else {
        end = begin + strcspn(begin, ":");
        rest = end;
    }
    if (*rest == ':') {
        ++rest;
        if (*rest == '\0') return false;
        for (const char *p = rest; *p != '\0'; ++p)
            if (*p < '0' || *p > '9') return false;
    } else if (*rest != '\0') {
        return false;
    }
    if (end > begin && end[-1] == '.') --end;
    const size_t length = static_cast<size_t>(end - begin);
    if (length == 0 || length >= out_size) return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = lower(begin[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == ':')) return false;
        out[i] = c;
    }
    out[length] = '\0';
    return true;
}

// Names under which home routers hand out the devices of their own network.
constexpr const char *const kNameSuffixes[] = {".local",       ".lan",       ".home",        ".home.arpa",
                                               ".internal",    ".localdomain", ".fritz.box", ".speedport.ip"};

/// Rule 1. `own_addresses`: the addresses of the device that the connection may end at, as text.
/// `hostname`: the mDNS host name without ".local". A request for any other name was sent to this
/// device by a foreign DNS answer (DNS rebinding) or through a forwarder.
inline bool host_allowed(const char *header, const char *const *own_addresses, size_t address_count, const char *hostname) {
    char host[80];
    if (!host_of(header, host, sizeof(host))) return false;
    for (size_t i = 0; i < address_count; ++i)
        if (own_addresses[i] != nullptr && own_addresses[i][0] != '\0' && equal_ignore_case(host, own_addresses[i])) return true;
    if (hostname == nullptr || hostname[0] == '\0') return false;
    const size_t name_length = strlen(hostname);
    if (strlen(host) < name_length) return false;
    for (size_t i = 0; i < name_length; ++i)
        if (host[i] != lower(hostname[i])) return false;
    const char *suffix = host + name_length;
    if (*suffix == '\0') return true;
    for (const char *allowed : kNameSuffixes)
        if (strcmp(suffix, allowed) == 0) return true;
    return false;
}

/// Rule 2. The Origin of a request must be "<scheme>://<the Host header as it was sent>".
inline bool origin_allowed(const char *origin, const char *host_header) {
    if (origin == nullptr || host_header == nullptr || host_header[0] == '\0') return false;
    const char *rest = strstr(origin, "://");
    if (rest == nullptr || rest == origin) return false;
    for (const char *p = origin; p < rest; ++p) {
        const char c = lower(*p);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return false;
    }
    return equal_ignore_case(rest + 3, host_header);
}

/// The value of cookie `name` in a Cookie header ("a=1; esynth=0123; b=2").
inline bool cookie_value(const char *header, const char *name, char *out, size_t out_size) {
    if (header == nullptr || out_size == 0) return false;
    const size_t name_length = strlen(name);
    for (const char *p = header; *p != '\0';) {
        while (*p == ' ' || *p == ';') ++p;
        const char *end = p + strcspn(p, ";");
        if (strncmp(p, name, name_length) == 0 && p[name_length] == '=') {
            const char *value = p + name_length + 1;
            size_t length = static_cast<size_t>(end - value);
            while (length > 0 && value[length - 1] == ' ') --length;
            if (length >= out_size) return false;
            memcpy(out, value, length);
            out[length] = '\0';
            return true;
        }
        p = end;
    }
    return false;
}

/// Compares all of both buffers, whatever they hold: the time taken says nothing about the content.
inline bool equal_constant_time(const void *a, const void *b, size_t length) {
    const auto *x = static_cast<const volatile uint8_t *>(a);
    const auto *y = static_cast<const volatile uint8_t *>(b);
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < length; ++i) difference = static_cast<uint8_t>(difference | (x[i] ^ y[i]));
    return difference == 0;
}

/// Exactly 2 * `bytes` hex digits.
inline bool from_hex(const char *hex, uint8_t *out, size_t bytes) {
    if (hex == nullptr || strlen(hex) != bytes * 2) return false;
    for (size_t i = 0; i < bytes * 2; ++i) {
        const char c = lower(hex[i]);
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) return false;
        out[i / 2] = static_cast<uint8_t>(i % 2 == 0 ? digit << 4 : out[i / 2] | digit);
    }
    return true;
}

/// `out` holds 2 * `bytes` + 1 characters.
inline void to_hex(const uint8_t *in, size_t bytes, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes; ++i) {
        out[2 * i] = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 15];
    }
    out[2 * bytes] = '\0';
}

/// Wait before the next password attempt: none after the first wrong one, then 1, 2, 4 ... 60 s.
inline uint32_t login_delay_ms(uint32_t failures) {
    if (failures < 2) return 0;
    const uint32_t steps = failures - 2;
    return steps >= 6 ? 60000u : 1000u << steps;
}

} // namespace Feature::Web::rules
