#pragma once

// Entity tags for presets (If-Match, synth_web_api.hpp) and web files (If-None-Match,
// web_server.hpp). Nothing here needs the device: tools/audio_engine_parity/web-guard-native.test.mjs
// checks it with the host compiler.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Feature::Web::etag {

/// CRC-32 (IEEE 802.3, as zlib's crc32). Start with 0 and pass the result on to continue.
inline uint32_t crc32(uint32_t crc, const void *data, size_t length) {
    static const uint32_t table[16] = {0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4,
                                       0x4DB26158, 0x5005713C, 0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
                                       0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C};
    const auto *p = static_cast<const uint8_t *>(data);
    crc = ~crc;
    for (size_t i = 0; i < length; ++i) {
        crc ^= p[i];
        crc = table[crc & 15] ^ (crc >> 4);
        crc = table[crc & 15] ^ (crc >> 4);
    }
    return ~crc;
}

constexpr size_t kTagSize = 12; // "\"0123abcd\"" and the end

/// The tag as it goes into the ETag header, quotes included.
inline void format(uint32_t crc, char (&out)[kTagSize]) {
    static const char digits[] = "0123456789abcdef";
    out[0] = '"';
    for (int i = 0; i < 8; ++i) out[1 + i] = digits[(crc >> (28 - 4 * i)) & 15];
    out[9] = '"';
    out[10] = '\0';
}

/// True if an If-Match / If-None-Match header names `tag` (with its quotes): one of a list, a weak
/// "W/" spelling, the tag without quotes, or "*".
inline bool matches(const char *header, const char *tag) {
    if (header == nullptr || tag == nullptr) return false;
    const size_t tag_length = strlen(tag);
    const char *bare = tag;
    size_t bare_length = tag_length;
    if (tag_length >= 2 && tag[0] == '"' && tag[tag_length - 1] == '"') {
        bare = tag + 1;
        bare_length = tag_length - 2;
    }
    for (const char *p = header; *p != '\0';) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        const char *end = p + strcspn(p, ",");
        const char *last = end;
        while (last > p && (last[-1] == ' ' || last[-1] == '\t')) --last;
        if (last - p == 1 && *p == '*') return true;
        if (last - p >= 2 && p[0] == 'W' && p[1] == '/') p += 2;
        if (last - p >= 2 && *p == '"' && last[-1] == '"') {
            ++p;
            --last;
        }
        if (static_cast<size_t>(last - p) == bare_length && strncmp(p, bare, bare_length) == 0) return true;
        p = end;
    }
    return false;
}

/// True if the query string ("a=1&v=3", without the "?") has the key.
inline bool query_has_key(const char *query, const char *key) {
    if (query == nullptr) return false;
    const size_t key_length = strlen(key);
    for (const char *p = query; *p != '\0';) {
        const char *end = p + strcspn(p, "&");
        if (strncmp(p, key, key_length) == 0 && (p[key_length] == '=' || p + key_length == end)) return true;
        p = *end == '&' ? end + 1 : end;
    }
    return false;
}

} // namespace Feature::Web::etag
