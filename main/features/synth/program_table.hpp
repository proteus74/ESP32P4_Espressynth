#pragma once

// The device's ProgramNumbers: stored in a file, which is written in the next output pause.

#include <atomic>
#include <mutex>
#include <new>

#include "cJSON.h"
#include "esp_heap_caps.h"

#include "PresetNames.hpp"
#include "ProgramNumbers.h"

namespace programs
{
namespace detail
{
constexpr const char *kPath = "/littlefs/ProgramNumbers.json";
inline ProgramNumbers *s_table = nullptr; // PSRAM
inline std::mutex s_mutex;
inline std::atomic<bool> s_dirty{false};
inline std::atomic<uint32_t> s_sequence{0};

inline void changed()
{
    s_dirty.store(true);
    ++s_sequence;
}

inline void fill(const cJSON *object)
{
    s_table->clear();
    const cJSON *entry = nullptr;
    cJSON_ArrayForEach(entry, object)
        if (cJSON_IsString(entry) && presetpaths::isSafeName(entry->valuestring)) s_table->assign(entry->valuestring, atoi(entry->string));
}
} // namespace detail

inline uint32_t sequence() { return detail::s_sequence.load(); }

// {"5":"Name", ...}. `existing`: leaves out presets that are not on the device any more.
inline cJSON *toJson(const presetnames::List *existing = nullptr)
{
    cJSON *object = cJSON_CreateObject();
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    if (detail::s_table == nullptr) return object;
    for (int number = 1; number <= ProgramNumbers::kCount; ++number)
    {
        const char *name = detail::s_table->name(number);
        if (name[0] == '\0' || (existing != nullptr && existing->indexOf(name) < 0)) continue;
        char key[8];
        snprintf(key, sizeof(key), "%d", number);
        cJSON_AddStringToObject(object, key, name);
    }
    return object;
}

inline void fromJson(const cJSON *object)
{
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    if (detail::s_table == nullptr) return;
    detail::fill(object);
    detail::changed();
}

// Call once, with LittleFS mounted.
inline void load()
{
    void *memory = heap_caps_malloc(sizeof(ProgramNumbers), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) return;
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    detail::s_table = new (memory) ProgramNumbers;
    FILE *file = fopen(detail::kPath, "rb");
    if (file == nullptr) return;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    auto *text = size > 0 && size < 64 * 1024
                     ? static_cast<char *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    if (text != nullptr)
    {
        cJSON *root = cJSON_ParseWithLength(text, fread(text, 1, size, file));
        detail::fill(root);
        cJSON_Delete(root);
        heap_caps_free(text);
    }
    fclose(file);
}

inline void saveIfChanged()
{
    if (!detail::s_dirty.exchange(false)) return;
    cJSON *root = toJson();
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == nullptr) return;
    if (FILE *file = fopen(detail::kPath, "wb"))
    {
        fwrite(text, 1, strlen(text), file);
        fclose(file);
    }
    cJSON_free(text);
}

inline bool name(int number, char *out, size_t outSize)
{
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    snprintf(out, outSize, "%s", detail::s_table != nullptr ? detail::s_table->name(number) : "");
    return out[0] != '\0';
}

inline int numberOf(const char *name)
{
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    return detail::s_table != nullptr ? detail::s_table->numberOf(name) : 0;
}

inline void assign(const char *name, int number)
{
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    if (detail::s_table != nullptr && detail::s_table->assign(name, number)) detail::changed();
}

inline void renamed(const char *oldName, const char *newName)
{
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    if (detail::s_table != nullptr && detail::s_table->renamed(oldName, newName)) detail::changed();
}

// 1, 2, 3, ... in the order of the preset list.
inline void numberAll()
{
    const presetnames::List names;
    const std::lock_guard<std::mutex> lock(detail::s_mutex);
    if (detail::s_table == nullptr) return;
    detail::s_table->clear();
    for (size_t i = 0; i < names.count() && i < ProgramNumbers::kCount; ++i) detail::s_table->assign(names[i], static_cast<int>(i) + 1);
    detail::changed();
}
} // namespace programs
