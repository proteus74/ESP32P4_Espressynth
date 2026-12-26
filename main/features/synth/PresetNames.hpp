#pragma once

// The names of the presets on the device, in the one order everything uses: the touch display's
// list, previous/next (display and MIDI) and the web editor. Reads the directory, so never call
// it from the render task.

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <strings.h>

#include "esp_heap_caps.h"

#include "PresetPaths.h"

namespace presetnames
{
// Count up when presets were added, renamed or deleted / when the content of any preset changed.
// Readers compare them with the value they last saw.
inline std::atomic<uint32_t> gNamesSequence{1}, gContentSequence{1};

// The files written since the display last read the descriptions, so that it opens only those:
// opening 250 presets takes 8 seconds. Taken by one reader, the display's storage task.
struct Changes
{
    static constexpr size_t kMaxPaths = 8;
    char paths[kMaxPaths][128];
    size_t count;
    bool all; // too many to remember
    bool contains(const char *path) const
    {
        for (size_t i = 0; i < count; ++i)
            if (strcmp(paths[i], path) == 0) return true;
        return all;
    }
};
inline Changes gChanges = {};
inline std::mutex gChangesMutex;

inline void contentChanged(const char *path)
{
    {
        const std::lock_guard<std::mutex> lock(gChangesMutex);
        if (!gChanges.contains(path))
        {
            if (gChanges.count == Changes::kMaxPaths || strlen(path) >= sizeof(gChanges.paths[0])) gChanges.all = true;
            else strcpy(gChanges.paths[gChanges.count++], path);
        }
    }
    ++gContentSequence;
}
// `path` = the file that is new, nullptr after deleting one.
inline void namesChanged(const char *path)
{
    if (path != nullptr) contentChanged(path);
    else ++gContentSequence;
    ++gNamesSequence;
}
inline void everythingChanged()
{
    {
        const std::lock_guard<std::mutex> lock(gChangesMutex);
        gChanges.all = true;
    }
    namesChanged(nullptr);
}
inline Changes takeChanges()
{
    const std::lock_guard<std::mutex> lock(gChangesMutex);
    const Changes changes = gChanges;
    gChanges.count = 0;
    gChanges.all = false;
    return changes;
}

// "current" is the file of the unnamed preset.
inline bool isReserved(const char *name) { return strcasecmp(name, "current") == 0; }

// Stricter than isSafeName(): for names typed on the device.
inline bool isAllowed(const char *name)
{
    return presetpaths::isSafeName(name) && !isReserved(name) && strchr(name, '"') == nullptr;
}

// Alphabetical, upper and lower case mixed.
inline int compare(const void *a, const void *b)
{
    const auto *left = static_cast<const char *>(a), *right = static_cast<const char *>(b);
    const int order = strcasecmp(left, right);
    return order != 0 ? order : strcmp(left, right);
}

class List
{
public:
    using Name = char[presetpaths::kMaxNameLen];

    List()
    {
        DIR *dir = opendir(presetpaths::kDir);
        if (dir == nullptr) return;
        while (const dirent *entry = readdir(dir))
        {
            const size_t length = strlen(entry->d_name);
            if (length < 6 || strcmp(entry->d_name + length - 5, ".json") != 0 ||
                strcmp(entry->d_name, "current.json") == 0 || length - 5 >= sizeof(Name))
                continue;
            if (count_ == capacity_ && !grow()) break;
            char *name = names_[count_];
            memcpy(name, entry->d_name, length - 5);
            name[length - 5] = '\0';
            if (presetpaths::isSafeName(name)) ++count_;
        }
        closedir(dir);
        if (count_ > 1) qsort(names_, count_, sizeof(Name), compare);
    }
    ~List() { heap_caps_free(names_); }
    List(const List &) = delete;
    List &operator=(const List &) = delete;

    size_t count() const { return count_; }
    const char *operator[](size_t index) const { return names_[index]; }

    // Exact name, -1 = not there.
    int indexOf(const char *name) const
    {
        for (size_t i = 0; i < count_; ++i)
            if (strcmp(names_[i], name) == 0) return static_cast<int>(i);
        return -1;
    }

    // The preset that already uses this name, whatever its upper and lower case; nullptr = free.
    const char *taken(const char *name) const
    {
        for (size_t i = 0; i < count_; ++i)
            if (strcasecmp(names_[i], name) == 0) return names_[i];
        return nullptr;
    }

    // The next free name for a copy of `name`: "Moog" -> "Moog 2", "Moog 2" -> "Moog 3".
    // "" (the unnamed preset) -> "New Preset".
    void freeName(const char *name, char *out, size_t outSize) const
    {
        if (name[0] == '\0')
        {
            name = "New Preset";
            if (taken(name) == nullptr)
            {
                snprintf(out, outSize, "%s", name);
                return;
            }
        }
        size_t length = strlen(name);
        size_t digits = length;
        while (digits > 0 && isdigit(static_cast<unsigned char>(name[digits - 1]))) --digits;
        if (digits < length && digits > 1 && name[digits - 1] == ' ') length = digits - 1;
        // Room for " 1234"; never cut inside a UTF-8 character.
        constexpr size_t kMaxStem = presetpaths::kMaxNameLen - 6;
        if (length > kMaxStem)
        {
            length = kMaxStem;
            while (length > 0 && (static_cast<unsigned char>(name[length]) & 0xC0) == 0x80) --length;
        }
        for (unsigned number = 2; number < 10000; ++number)
        {
            snprintf(out, outSize, "%.*s %u", static_cast<int>(length), name, number);
            if (taken(out) == nullptr) return;
        }
    }

private:
    bool grow()
    {
        const size_t capacity = capacity_ == 0 ? 64 : capacity_ * 2;
        auto *names = static_cast<Name *>(
            heap_caps_realloc(names_, capacity * sizeof(Name), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (names == nullptr) return false;
        names_ = names;
        capacity_ = capacity;
        return true;
    }

    Name *names_ = nullptr;
    size_t count_ = 0, capacity_ = 0;
};
} // namespace presetnames
