#pragma once

// Save as, duplicate, rename and delete for the presets on the device: used by the touch display
// (through main.cpp) and by the web API. All of it writes to flash at once and stalls the audio,
// so the output is muted meanwhile. Call from tasks that may block, never from the render task.

#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ParamJournal.hpp"
#include "PresetNames.hpp"
#include "PresetPaths.h"
#include "PresetWriteCache.hpp"
#include "synth_manager.hpp"

namespace presetactions
{
enum class Result : uint8_t { Ok, InvalidName, NotFound, NameTaken, StorageFull, Failed };

namespace detail
{
struct MutedOutput
{
    MutedOutput()
    {
        Feature::Synth::engine().setOutputMuted(true);
        vTaskDelay(pdMS_TO_TICKS(50)); // what is still in the DMA ring plays out first
    }
    ~MutedOutput() { Feature::Synth::engine().setOutputMuted(false); }
    MutedOutput(const MutedOutput &) = delete;
};

struct Buffer
{
    char *data = nullptr; // PSRAM
    size_t size = 0;
    ~Buffer() { heap_caps_free(data); }
};

// The newest state of a preset file or sidecar: a parked write wins over the file.
inline bool read(const char *path, Buffer &out)
{
    out.data = presetcache::copyPending(path, out.size);
    if (out.data != nullptr) return true;
    struct stat st = {};
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode) || st.st_size <= 0) return false;
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return false;
    out.data = static_cast<char *>(heap_caps_malloc(st.st_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (out.data != nullptr) out.size = fread(out.data, 1, st.st_size, file);
    fclose(file);
    return out.data != nullptr && out.size == static_cast<size_t>(st.st_size);
}

inline bool sidecarPath(const char *presetPath, char *out, size_t outSize)
{
    return paramjournal::detail::sidecarPath(presetPath, out, outSize);
}

// Writes the preset `name` with its journal. An existing preset stays as it is if there is no room.
inline Result write(const char *name, const Buffer &preset, const Buffer &journal)
{
    char path[presetcache::kMaxPathLen], sidecar[presetcache::kMaxPathLen];
    presetpaths::pathForName(name, path, sizeof(path));
    if (!sidecarPath(path, sidecar, sizeof(sidecar))) return Result::InvalidName;
    size_t total = 0, used = 0;
    constexpr size_t kReserve = 32 * 1024; // block rounding, directory, what is still parked
    if (esp_littlefs_info(Feature::LittleFS::PARTITION_LABEL, &total, &used) == ESP_OK &&
        total - used < preset.size + journal.size + kReserve)
        return Result::StorageFull;

    const MutedOutput muted;
    struct stat st = {};
    const bool existed = stat(path, &st) == 0;
    if (!presetcache::writeNow(path, preset.data, preset.size)) return Result::Failed;
    paramjournal::forget(path); // of a preset that is being overwritten
    if (journal.size > 2 && !presetcache::writeNow(sidecar, journal.data, journal.size)) // "[]" = empty
    {
        if (!existed) unlink(path);
        return Result::Failed;
    }
    presetnames::namesChanged(path);
    return Result::Ok;
}
} // namespace detail

// Stores what is playing now as `name` and loads it: the active preset's file with the Knob,
// Button, ... values of this moment. The preset left behind keeps what was saved with it.
inline Result saveAs(const char *name, bool overwrite)
{
    if (!presetnames::isAllowed(name)) return Result::InvalidName;
    char target[presetpaths::kMaxNameLen];
    snprintf(target, sizeof(target), "%s", name);
    {
        const presetnames::List names;
        if (const char *existing = names.taken(name))
        {
            if (!overwrite) return Result::NameTaken;
            snprintf(target, sizeof(target), "%s", existing);
        }
    }
    char activePath[300], activeName[presetpaths::kMaxNameLen];
    presetpaths::resolveActivePath(activePath, sizeof(activePath), activeName, sizeof(activeName));
    if (strcmp(activeName, target) == 0)
    {
        paramjournal::saveNow();
        return Result::Ok;
    }

    detail::Buffer preset, journal;
    if (!detail::read(activePath, preset)) return Result::NotFound;
    if (!paramjournal::snapshot(activePath, journal.data, journal.size))
    {
        char sidecar[presetcache::kMaxPathLen];
        if (detail::sidecarPath(activePath, sidecar, sizeof(sidecar))) detail::read(sidecar, journal);
    }
    const Result result = detail::write(target, preset, journal);
    if (result == Result::Ok && !Feature::Synth::request_preset_name(target)) return Result::Failed;
    return result;
}

// Copies a preset as saved ("" = the unnamed one) to the next free name, returned in newName.
inline Result duplicate(const char *name, char *newName, size_t newNameSize)
{
    char path[presetcache::kMaxPathLen], sidecar[presetcache::kMaxPathLen];
    if (name[0] == '\0') snprintf(path, sizeof(path), "%s", presetpaths::unnamedPath());
    else if (presetpaths::isSafeName(name)) presetpaths::pathForName(name, path, sizeof(path));
    else return Result::InvalidName;
    detail::Buffer preset, journal;
    if (!detail::read(path, preset)) return Result::NotFound;
    if (detail::sidecarPath(path, sidecar, sizeof(sidecar))) detail::read(sidecar, journal);
    presetnames::List().freeName(name, newName, newNameSize);
    return detail::write(newName, preset, journal);
}

// Renames file and journal. The loaded preset is reloaded under its new name, which every browser
// and the touch display follow like any preset change.
inline Result rename(const char *oldName, const char *newName, bool *wasActive = nullptr)
{
    if (!presetpaths::isSafeName(oldName) || !presetpaths::isSafeName(newName) || presetnames::isReserved(newName) ||
        strcmp(oldName, newName) == 0)
        return Result::InvalidName;
    {
        const presetnames::List names;
        if (names.indexOf(oldName) < 0) return Result::NotFound;
        const char *existing = names.taken(newName); // changing only upper and lower case is fine
        if (names.indexOf(newName) >= 0 || (existing != nullptr && strcasecmp(oldName, newName) != 0))
            return Result::NameTaken;
    }
    char activePath[300], activeName[presetpaths::kMaxNameLen];
    presetpaths::resolveActivePath(activePath, sizeof(activePath), activeName, sizeof(activeName));
    const bool active = strcmp(activeName, oldName) == 0;
    if (wasActive != nullptr) *wasActive = active;

    char oldPath[presetcache::kMaxPathLen], newPath[presetcache::kMaxPathLen];
    char oldLive[presetcache::kMaxPathLen], newLive[presetcache::kMaxPathLen];
    presetpaths::pathForName(oldName, oldPath, sizeof(oldPath));
    presetpaths::pathForName(newName, newPath, sizeof(newPath));
    if (!detail::sidecarPath(oldPath, oldLive, sizeof(oldLive)) || !detail::sidecarPath(newPath, newLive, sizeof(newLive)))
        return Result::InvalidName;

    const detail::MutedOutput muted;
    if (active) paramjournal::saveNow(); // journaled knob values go to the sidecar first
    presetcache::flushAll();             // parked writes must be on flash before the files move
    if (::rename(oldPath, newPath) != 0) return Result::Failed;
    struct stat st = {};
    if (stat(oldLive, &st) == 0) ::rename(oldLive, newLive);
    paramjournal::forget(oldPath); // in-memory journal state of the old name; the sidecar already moved
    programs::renamed(oldName, newName);
    presetnames::namesChanged(newPath);
    if (active) Feature::Synth::request_preset_name(newName);
    return Result::Ok;
}

// Deletes a preset for good. If it was loaded, `loadNeighbour` continues with the next one in the
// list (the previous one after the last), otherwise with the unnamed preset.
inline Result remove(const char *name, bool loadNeighbour, bool *wasActive = nullptr)
{
    if (!presetpaths::isSafeName(name)) return Result::InvalidName;
    char neighbour[presetpaths::kMaxNameLen] = {};
    {
        const presetnames::List names;
        const int index = names.indexOf(name);
        if (index < 0) return Result::NotFound;
        const int next = static_cast<size_t>(index) + 1 < names.count() ? index + 1 : index - 1;
        if (loadNeighbour && next >= 0) snprintf(neighbour, sizeof(neighbour), "%s", names[next]);
    }
    char activePath[300], activeName[presetpaths::kMaxNameLen];
    presetpaths::resolveActivePath(activePath, sizeof(activePath), activeName, sizeof(activeName));
    const bool active = strcmp(activeName, name) == 0;
    if (wasActive != nullptr) *wasActive = active;

    char path[presetcache::kMaxPathLen];
    presetpaths::pathForName(name, path, sizeof(path));
    const detail::MutedOutput muted;
    presetcache::discard(path); // a parked write must not bring the file back
    if (unlink(path) != 0) return Result::Failed;
    paramjournal::forget(path);
    programs::assign(name, 0);
    presetnames::namesChanged(nullptr);
    if (active) // both also set the "last active" marker
    {
        if (neighbour[0] != '\0') Feature::Synth::request_preset_name(neighbour);
        else Feature::Synth::request_current_preset();
    }
    return Result::Ok;
}
} // namespace presetactions
