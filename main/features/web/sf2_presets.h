#pragma once

// The preset list of a SoundFont 2 file (GET /api/soundfont/presets, synth_web_api.hpp). Reads only
// the chunk headers and the "phdr" records, never the samples. Nothing here needs the device:
// tools/audio_engine_parity/web-guard-native.test.mjs checks it with the host compiler.
//
//   RIFF <size> "sfbk"
//     LIST <size> "INFO" ...
//     LIST <size> "sdta" ...                  the samples: skipped
//     LIST <size> "pdta"
//       "phdr" <size>  records of 38 bytes:   name[20], preset (u16), bank (u16), 14 bytes more
//       ...                                   the last record ("EOP") only ends the list

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Feature::Web::sf2 {

struct Preset {
    uint16_t bank;
    uint16_t preset;
    char name[21];
};

constexpr uint32_t kRecordSize = 38;
constexpr int kMaxChunks = 64; // a file with more chunks than this on one level is not a SoundFont

/// Reads `length` bytes at `offset` of the file; false if they are not there.
using ReadFn = bool (*)(void *context, uint32_t offset, void *buffer, uint32_t length);

namespace detail {
struct Chunk {
    char id[4];
    uint32_t size;
};

inline bool chunk_at(ReadFn read, void *context, uint32_t offset, uint32_t end, Chunk &chunk) {
    uint8_t raw[8];
    if (offset > end || end - offset < sizeof(raw) || !read(context, offset, raw, sizeof(raw))) return false;
    memcpy(chunk.id, raw, 4);
    chunk.size = raw[4] | raw[5] << 8 | raw[6] << 16 | static_cast<uint32_t>(raw[7]) << 24;
    return chunk.size <= end - offset - sizeof(raw);
}

inline bool is(const char *id, const char *name) {
    return memcmp(id, name, 4) == 0;
}

// Chunks are padded to an even length.
inline uint32_t after(uint32_t offset, const Chunk &chunk, uint32_t end) {
    const uint64_t next = static_cast<uint64_t>(offset) + 8 + chunk.size + (chunk.size & 1);
    return next > end ? end : static_cast<uint32_t>(next);
}
} // namespace detail

/// Calls `visit(const Preset &)` for every preset, in file order, at most `limit` times. Returns
/// how many the file has, or -1 if it is not a SoundFont 2 file.
template <typename Visit> inline int for_each_preset(ReadFn read, void *context, uint32_t file_size, int limit, Visit &&visit) {
    char form[12];
    if (file_size < sizeof(form) || !read(context, 0, form, sizeof(form)) || !detail::is(form, "RIFF") ||
        !detail::is(form + 8, "sfbk"))
        return -1;
    detail::Chunk list{};
    uint32_t offset = sizeof(form);
    for (int i = 0; i < kMaxChunks && detail::chunk_at(read, context, offset, file_size, list); ++i, offset = detail::after(offset, list, file_size)) {
        char type[4];
        if (!detail::is(list.id, "LIST") || list.size < sizeof(type) || !read(context, offset + 8, type, sizeof(type)) ||
            !detail::is(type, "pdta"))
            continue;
        const uint32_t end = offset + 8 + list.size;
        detail::Chunk chunk{};
        uint32_t inner = offset + 12;
        for (int j = 0; j < kMaxChunks && detail::chunk_at(read, context, inner, end, chunk); ++j, inner = detail::after(inner, chunk, end)) {
            if (!detail::is(chunk.id, "phdr")) continue;
            const uint32_t records = chunk.size / kRecordSize;
            if (records == 0 || records > 0x7FFF) return -1;
            const int count = static_cast<int>(records) - 1; // without the end record
            for (int k = 0; k < count && k < limit; ++k) {
                uint8_t raw[kRecordSize];
                if (!read(context, inner + 8 + static_cast<uint32_t>(k) * kRecordSize, raw, sizeof(raw))) return -1;
                Preset preset{};
                memcpy(preset.name, raw, 20); // not always terminated in the file
                preset.preset = static_cast<uint16_t>(raw[20] | raw[21] << 8);
                preset.bank = static_cast<uint16_t>(raw[22] | raw[23] << 8);
                visit(preset);
            }
            return count;
        }
        return -1; // a preset list without "phdr"
    }
    return -1;
}

} // namespace Feature::Web::sf2
