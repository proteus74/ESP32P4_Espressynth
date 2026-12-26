#pragma once

// Title, description and author of a preset for GET /api/presets?meta=1 (synth_web_api.hpp), read
// from the start of its JSON text without parsing the whole preset (up to 256 KB). The editor writes
// them as string members of the top-level object, before the widgets. Members of the same name
// deeper inside (a page has a "title" too) do not count. Nothing here needs the device:
// tools/audio_engine_parity/web-guard-native.test.mjs checks it with the host compiler.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace presetmeta {

struct Meta {
    char title[64];
    char description[160];
    char author[48];
};

namespace detail {
inline int hex_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// Reads the JSON string that starts at text[i] (the opening quote) into `out` as UTF-8, cut at a
// character boundary if it does not fit. Line breaks and tabs become spaces. Returns the index
// behind the closing quote, or `length` if the text ends first. `out` may be nullptr.
inline size_t read_string(const char *text, size_t length, size_t i, char *out, size_t out_size) {
    size_t used = 0;
    const auto put = [&](uint32_t code) {
        char bytes[3];
        size_t count = 0;
        if (code < 0x20) code = ' ';
        if (code < 0x80) {
            bytes[count++] = static_cast<char>(code);
        } else if (code < 0x800) {
            bytes[count++] = static_cast<char>(0xC0 | code >> 6);
            bytes[count++] = static_cast<char>(0x80 | (code & 0x3F));
        } else {
            bytes[count++] = static_cast<char>(0xE0 | code >> 12);
            bytes[count++] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            bytes[count++] = static_cast<char>(0x80 | (code & 0x3F));
        }
        if (out == nullptr || used + count >= out_size) {
            out = nullptr; // full: nothing more is taken
            return;
        }
        memcpy(out + used, bytes, count);
        used += count;
    };
    char *const start = out;
    for (++i; i < length; ++i) {
        const char c = text[i];
        if (c == '"') {
            ++i;
            break;
        }
        if (c != '\\') {
            // Bytes of one UTF-8 character stay together: a new one starts only if all of it fits.
            const auto byte = static_cast<uint8_t>(c);
            if (byte < 0x80) {
                put(byte);
            } else if (out != nullptr) {
                size_t count = 1;
                while (i + count < length && (static_cast<uint8_t>(text[i + count]) & 0xC0) == 0x80) ++count;
                if (used + count < out_size) {
                    memcpy(out + used, text + i, count);
                    used += count;
                } else {
                    out = nullptr;
                }
                i += count - 1;
            }
            continue;
        }
        if (++i >= length) break;
        const char escaped = text[i];
        if (escaped == 'u' && i + 4 < length) {
            uint32_t code = 0;
            for (int k = 1; k <= 4; ++k) {
                const int digit = hex_digit(text[i + k]);
                code = code << 4 | static_cast<uint32_t>(digit < 0 ? 0 : digit);
            }
            i += 4;
            put(code >= 0xD800 && code <= 0xDFFF ? '?' : code); // half of a pair outside the 16 bit range
        } else {
            put(escaped == 'n' || escaped == 'r' || escaped == 't' || escaped == 'b' || escaped == 'f' ? ' '
                                                                                                        : static_cast<uint8_t>(escaped));
        }
    }
    if (start != nullptr && out_size > 0) start[used] = '\0';
    return i;
}
} // namespace detail

/// Fills `meta` from the first `length` bytes of a preset (need not be the whole text). What is
/// missing stays empty.
inline void scan(const char *text, size_t length, Meta &meta) {
    meta = {};
    int depth = 0;
    bool seen[3] = {};
    for (size_t i = 0; i < length;) {
        const char c = text[i];
        if (c == '{' || c == '[') {
            ++depth;
            ++i;
        } else if (c == '}' || c == ']') {
            --depth;
            ++i;
        } else if (c == '"') {
            char key[16] = "";
            const size_t after_key = detail::read_string(text, length, i, depth == 1 ? key : nullptr, sizeof(key));
            size_t value = after_key;
            while (value < length && (text[value] == ' ' || text[value] == '\t' || text[value] == '\r' || text[value] == '\n')) ++value;
            if (depth != 1 || value >= length || text[value] != ':') { // a value, or a member further inside
                i = after_key;
                continue;
            }
            ++value;
            while (value < length && (text[value] == ' ' || text[value] == '\t' || text[value] == '\r' || text[value] == '\n')) ++value;
            i = value;
            if (value >= length || text[value] != '"') continue;
            if (strcmp(key, "title") == 0 && !seen[0]) {
                i = detail::read_string(text, length, value, meta.title, sizeof(meta.title));
                seen[0] = true;
            } else if (strcmp(key, "description") == 0 && !seen[1]) {
                i = detail::read_string(text, length, value, meta.description, sizeof(meta.description));
                seen[1] = true;
            } else if (strcmp(key, "author") == 0 && !seen[2]) {
                i = detail::read_string(text, length, value, meta.author, sizeof(meta.author));
                seen[2] = true;
            } else {
                i = detail::read_string(text, length, value, nullptr, 0);
            }
            if (seen[0] && seen[1] && seen[2]) return;
        } else {
            ++i;
        }
    }
}

} // namespace presetmeta
