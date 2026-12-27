#pragma once

// Deferred preset writes. A preset save from the browser used to go straight to LittleFS:
// every flash erase/write disables the cache and stalls the render task's flash-resident
// code, audible as dropouts while playing. Saves are parked in PSRAM instead and written by
// a low-priority task once the audio output has been silent for a moment - never while audio
// plays (a former 60 s safety-net write did exactly that and dropped out). The tradeoff: a
// power loss during an uninterrupted performance loses the pending save. Readers that must see the latest state (the engine's
// preset loader, GET /api/preset) take the pending copy; a preset change, backup export or
// shutdown-like path calls flushAll() first so nothing is lost or served stale.
//
// A write that fails (flash full, file system error) keeps its entry: readers still get the newest
// state from it, the listener is told once (the web API sends "presetSaveFailed") and the write is
// tried again in a later output pause.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace presetcache
{
constexpr size_t kMaxEntries = 4;
constexpr size_t kMaxPathLen = 128;
constexpr uint32_t kSilentMs = 700; // output quiet this long -> write now
constexpr int64_t kRetryUs = 5000000; // a failed write is tried again after this
constexpr const char *kTag = "preset_cache";
constexpr const char *kPreviousSuffix = ".bak"; // "<file>.bak": the version before the editing session

using SilentForFn = bool (*)(uint32_t ms);
using FailedFn = void (*)(const char *path);

struct Entry
{
    char path[kMaxPathLen];
    char *data;   // PSRAM, owned
    size_t size;
    int64_t stagedUs;
    uint32_t crc;      // of data, as given to stage() (the preset's ETag)
    int64_t retryUs;   // after a failed write: not before this time
    bool keepPrevious; // the file being replaced is kept as "<path>.bak" first
    bool reported;     // the listener knows that this write fails
};

// What the cache wrote last: the ETag of those files is known without reading them.
struct Written
{
    char path[kMaxPathLen];
    uint32_t crc;
    bool valid;
};

namespace detail
{
inline Entry gEntries[kMaxEntries] = {};
inline SemaphoreHandle_t gMutex = nullptr;
inline SilentForFn gSilentFor = nullptr;
inline FailedFn gOnFailed = nullptr;
inline TaskHandle_t gTask = nullptr;
inline Written gWritten[kMaxEntries] = {};
inline size_t gWrittenNext = 0;

inline void lock() { xSemaphoreTakeRecursive(gMutex, portMAX_DELAY); }
inline void unlock() { xSemaphoreGiveRecursive(gMutex); }

inline Entry *find(const char *path)
{
    for (auto &e : gEntries)
        if (e.data != nullptr && strcmp(e.path, path) == 0) return &e;
    return nullptr;
}

// Atomic replace: temp file + rename, same as the former inline handler code.
inline bool writeFile(const char *path, const char *data, size_t size)
{
    char tmp[kMaxPathLen + 5];
    const size_t n = strnlen(path, kMaxPathLen - 1); // stage() already bounds the path
    memcpy(tmp, path, n);
    memcpy(tmp + n, ".tmp", 5);
    FILE *f = fopen(tmp, "wb");
    if (f == nullptr)
    {
        ESP_LOGE(kTag, "%s could not be opened for writing", path);
        return false;
    }
    const bool ok = fwrite(data, 1, size, f) == size;
    const bool closed = fclose(f) == 0;
    if (!ok || !closed || rename(tmp, path) != 0)
    {
        unlink(tmp);
        ESP_LOGE(kTag, "%s could not be written", path);
        return false;
    }
    return true;
}

// Caller holds the lock.
inline void forgetWrittenLocked(const char *path)
{
    for (auto &w : gWritten)
        if (path == nullptr || strcmp(w.path, path) == 0) w.valid = false;
}

inline void rememberWrittenLocked(const char *path, uint32_t crc)
{
    forgetWrittenLocked(path);
    Written &w = gWritten[gWrittenNext];
    gWrittenNext = (gWrittenNext + 1) % kMaxEntries;
    snprintf(w.path, sizeof(w.path), "%s", path);
    w.crc = crc;
    w.valid = true;
}

// Copies the file as it is on flash to "<path>.bak" (temp file + rename). Without the file, or
// without room for the copy, there is simply no kept version.
inline void keepPrevious(const char *path)
{
    char bak[kMaxPathLen + 5], tmp[kMaxPathLen + 9];
    snprintf(bak, sizeof(bak), "%.*s%s", static_cast<int>(kMaxPathLen - 1), path, kPreviousSuffix);
    snprintf(tmp, sizeof(tmp), "%s.tmp", bak);
    FILE *in = fopen(path, "rb");
    if (in == nullptr) return;
    FILE *out = fopen(tmp, "wb");
    auto *buffer = static_cast<char *>(heap_caps_malloc(2048, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    bool ok = out != nullptr && buffer != nullptr;
    for (size_t n; ok && (n = fread(buffer, 1, 2048, in)) > 0;) ok = fwrite(buffer, 1, n, out) == n;
    heap_caps_free(buffer);
    fclose(in);
    if (out != nullptr && fclose(out) != 0) ok = false;
    if (!ok || rename(tmp, bak) != 0) unlink(tmp);
}

// Caller holds the lock. Writes one entry (under the lock so a concurrent stage() for the same
// path cannot interleave; staging waits a few ms at most). True: on flash, the slot is free.
// False: the entry stays as it is and is tried again later.
inline bool flushEntry(Entry &e)
{
    if (e.keepPrevious)
    {
        keepPrevious(e.path);
        e.keepPrevious = false;
    }
    if (!writeFile(e.path, e.data, e.size))
    {
        e.retryUs = esp_timer_get_time() + kRetryUs;
        if (!e.reported && gOnFailed != nullptr) gOnFailed(e.path);
        e.reported = true;
        return false;
    }
    rememberWrittenLocked(e.path, e.crc);
    heap_caps_free(e.data);
    e.data = nullptr;
    e.size = 0;
    return true;
}

inline void writerTask(void *)
{
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(100));
        lock();
        const int64_t now = esp_timer_get_time();
        bool pending = false;
        for (const auto &e : gEntries)
            if (e.data != nullptr && now >= e.retryUs) pending = true;
        if (pending && gSilentFor != nullptr && gSilentFor(kSilentMs))
        {
            bool written = false;
            for (auto &e : gEntries)
                if (e.data != nullptr && now >= e.retryUs && flushEntry(e)) written = true;
            if (written) ESP_LOGI(kTag, "deferred preset write done (silence)");
        }
        unlock();
    }
}
} // namespace detail

// Call once (Feature::Synth::init). silentFor(ms) must answer "has the audio output been
// quiet for at least ms" from any task.
inline void init(SilentForFn silentFor)
{
    if (detail::gMutex == nullptr) detail::gMutex = xSemaphoreCreateRecursiveMutex();
    detail::gSilentFor = silentFor;
    if (detail::gTask == nullptr)
        xTaskCreatePinnedToCore(&detail::writerTask, "preset_writer", 4096, nullptr, 2, &detail::gTask, 0);
}

inline bool ready() { return detail::gMutex != nullptr; }

// Told once per write that fails, with the lock held and from the writing task: keep it short.
inline void setFailedListener(FailedFn listener) { detail::gOnFailed = listener; }

// Takes ownership of `data` (heap_caps allocation) when it returns true. Replaces an older pending
// copy of the same path; with every slot in use the oldest one is written out first (false if
// that fails: nothing can be written). `crc`: the caller's checksum of `data`, see knownCrc().
// `keepPrevious`: the file that this write replaces is first kept as "<path>.bak".
inline bool stage(const char *path, char *data, size_t size, uint32_t crc = 0, bool keepPrevious = false)
{
    if (!ready() || strlen(path) >= kMaxPathLen) return false;
    detail::lock();
    Entry *slot = detail::find(path);
    if (slot != nullptr)
    {
        heap_caps_free(slot->data);
        keepPrevious = keepPrevious || slot->keepPrevious; // not written yet: still the first save
    }
    else
    {
        Entry *oldest = nullptr;
        for (auto &e : detail::gEntries)
        {
            if (e.data == nullptr) { slot = &e; break; }
            if (oldest == nullptr || e.stagedUs < oldest->stagedUs) oldest = &e;
        }
        if (slot == nullptr)
        {
            if (!detail::flushEntry(*oldest))
            {
                detail::unlock();
                return false;
            }
            slot = oldest;
        }
        snprintf(slot->path, sizeof(slot->path), "%s", path);
    }
    slot->data = data;
    slot->size = size;
    slot->stagedUs = esp_timer_get_time();
    slot->crc = crc;
    slot->retryUs = 0;
    slot->keepPrevious = keepPrevious;
    slot->reported = false;
    detail::unlock();
    return true;
}

// The checksum of what `path` holds now, if the cache knows it without reading the file: of a
// parked write, or of the file as the cache wrote it last.
inline bool knownCrc(const char *path, uint32_t &crc)
{
    if (!ready()) return false;
    detail::lock();
    bool known = false;
    if (const Entry *e = detail::find(path))
    {
        crc = e->crc;
        known = true;
    }
    for (const auto &w : detail::gWritten)
    {
        if (known || !w.valid || strcmp(w.path, path) != 0) continue;
        crc = w.crc;
        known = true;
    }
    detail::unlock();
    return known;
}

// `path` (nullptr: any file) changed without the cache: renamed, uploaded, restored, deleted.
inline void forgetWritten(const char *path = nullptr)
{
    if (!ready()) return;
    detail::lock();
    detail::forgetWrittenLocked(path);
    detail::unlock();
}

// Returns a heap_caps copy (PSRAM, caller frees) of the pending data for `path`, or nullptr.
inline char *copyPending(const char *path, size_t &size)
{
    if (!ready()) return nullptr;
    detail::lock();
    char *copy = nullptr;
    size = 0;
    if (Entry *e = detail::find(path))
    {
        copy = static_cast<char *>(heap_caps_malloc(e->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (copy != nullptr)
        {
            memcpy(copy, e->data, e->size);
            size = e->size;
        }
    }
    detail::unlock();
    return copy;
}

inline bool hasPending(const char *path)
{
    if (!ready()) return false;
    detail::lock();
    const bool pending = detail::find(path) != nullptr;
    detail::unlock();
    return pending;
}

// Drops a pending write for `path` without writing it (the file is being deleted).
inline void discard(const char *path)
{
    if (!ready()) return;
    detail::lock();
    if (Entry *e = detail::find(path))
    {
        heap_caps_free(e->data);
        e->data = nullptr;
        e->size = 0;
    }
    detail::forgetWrittenLocked(path);
    detail::unlock();
}

// Writes `path` now instead of parking it; an older parked copy is dropped. False = nothing changed.
// Stalls the audio, see flushAll(). The caller keeps `data`.
inline bool writeNow(const char *path, const char *data, size_t size)
{
    if (!ready() || strlen(path) >= kMaxPathLen) return false;
    detail::lock();
    const bool written = detail::writeFile(path, data, size);
    if (written) discard(path);
    detail::unlock();
    return written;
}

// Writes everything pending now (preset change, backup export). Blocks the caller for the
// flash write - only from tasks that may stall (httpd, LVGL), never the render task.
// False if a write failed; that entry stays pending.
inline bool flushAll()
{
    if (!ready()) return true;
    bool all = true;
    detail::lock();
    for (auto &e : detail::gEntries)
        if (e.data != nullptr && !detail::flushEntry(e)) all = false;
    detail::unlock();
    return all;
}
} // namespace presetcache
