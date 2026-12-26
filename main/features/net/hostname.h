#pragma once

#include <cstddef>
#include <cstdint>

namespace Feature::Net {

/// Network name from the device name: lower case letters, digits and single hyphens ("Studio Synth" -> "studio-synth").
/// Umlauts are spelled out, everything else becomes a hyphen. Nothing left: "espressynth".
inline void make_hostname(const char *name, char *out, size_t out_size) {
    size_t length = 0;
    const auto put = [&](char c) {
        if (c == '-' && (length == 0 || out[length - 1] == '-')) return;
        if (length + 1 < out_size) out[length++] = c;
    };
    for (const auto *p = reinterpret_cast<const uint8_t *>(name); *p != 0; ++p) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) put(static_cast<char>(*p));
        else if (*p >= 'A' && *p <= 'Z') put(static_cast<char>(*p + 32));
        else if (*p == 0xC3 && p[1] != 0) {
            switch (*++p) {
                case 0xA4: case 0x84: put('a'); put('e'); break;
                case 0xB6: case 0x96: put('o'); put('e'); break;
                case 0xBC: case 0x9C: put('u'); put('e'); break;
                case 0x9F: put('s'); put('s'); break;
                default: put('-');
            }
        } else put('-');
    }
    while (length > 0 && out[length - 1] == '-') --length;
    out[length] = '\0';
    if (length == 0)
        for (const char *p = "espressynth"; *p != '\0'; ++p) { out[length++] = *p; out[length] = '\0'; }
}

} // namespace Feature::Net
