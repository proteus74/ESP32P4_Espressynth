#pragma once

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <new>

#include <dirent.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_err.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "LiveParamMsg.h"
#include "MemoryDiagnostics.h"
#include "PresetChangedMsg.h"
#include "PresetPaths.h"
#include "SafeStart.h"
#include "PresetWriteCache.hpp"
#include "SamplePaths.h"
#include "UsbMidiEvent.h"
#include "driver/gpio.h"
#include "soc/soc_caps.h"

#include "features/filesystem/littlefs_manager.hpp"
#include "features/io/gpio_manager.hpp"
#include "features/net/mdns_name.hpp"
#include "features/system/crash_report.hpp"
#include "features/io/hardware_settings.hpp"
#include "boards/board_init.hpp"
#include "features/io/led_strip_manager.hpp"
#include "features/io/i2c_device_registry.h"
#include "features/sd_card/sd_card_manager.hpp"
#include "features/update/update_manager.hpp"
#include "features/web/web_server.hpp"
#if defined(CONFIG_APP_ENABLE_WIFI)
    #include "features/wifi/wifi_manager.hpp"
#endif
#include "synth_manager.hpp"
#include "features/panel/panel_manager.hpp"
#include "preset_actions.hpp"
#include "features/display/touch_ui.hpp"
#include "version.h"

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
    #include "features/usb/host/usb_midi_host.hpp"
#endif
#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    #include "features/ble/ble_manager.hpp"
#endif

// REST + WebSocket API for the synth engine's browser patch-editor UI (data/index.html,
// data/static/* - ported from JoLa-EspressynthP4's web/WebServer.cpp/.h, ~2200 lines there).
// Registers its routes on Feature::Web's shared httpd server; see
// Feature::Web::begin()/register_catch_all()'s comments for why register_web_routes() must run
// between those two calls.
//
// Deliberately NOT ported here: WebServer.cpp's /api/settings/network, /api/wifi/*, /api/ble/*
// routes and its UsbMidiClassDriver-based multi-device MIDI port list/connect/disconnect
// (/api/midi/connect, /api/midi/connect, /api/midi/disconnect) - this project already has its
// own Wi-Fi/Ethernet/BLE configuration surface, and its MIDI transports (features/usb/host/
// usb_midi_host.hpp, features/usb/device/usb_device_midi.hpp, features/ble/ble_midi_host.hpp)
// don't expose the multi-device tracking/selection API that port list needs. GET
// /api/midi/devices below reports simple per-transport availability instead.
namespace Feature::Synth {

namespace {
constexpr const char *WEB_API_TAG = "SynthWebApi";
constexpr size_t kMaxPathLen = 300;
constexpr size_t kMaxPresetBodyLen = 256 * 1024;
constexpr const char *kEmptyPresetJson = "{\"widgets\":[],\"connections\":[]}";
constexpr size_t kUploadSafetyMarginBytes = 4096; // headroom below reported free space
constexpr size_t kMaxWsClients = 12; // must cover Feature::Web::begin()'s config.max_open_sockets
constexpr size_t kMaxWsFrameLen = 8192; // includes the complete GPIO/device-settings messages

struct BroadcastWork {
    std::atomic<bool> *pending = nullptr;
    // Payload follows the struct in the same allocation, sized to the frame (a MIDI event is
    // ~230 B; a fixed 4 KB member cost one PSRAM block of that size per event).
    char *json = nullptr;
};

// A long HTTP transfer must not queue a new copy of periodic status every tick.
// Keep at most one outstanding frame per kind, leaving control slots for events.
std::atomic<bool> cpu_status_pending{false};
std::atomic<bool> node_status_pending{false};
std::atomic<bool> cv_status_pending{false};
std::atomic<bool> sampler_status_pending{false};
// MIDI events for the browser (knob display + MIDI log). httpd's work queue is small and
// drops silently when full, so nothing here is sent straight from the MIDI task:
//  - control changes are LATEST-WINS per (channel, controller): a fast multi-fader sweep
//    would otherwise flood the queue, and a dropped frame loses that fader's FINAL value.
//    Packed value: 0 = nothing pending, else 0x80 | value.
//  - every other event (notes, program change, ...) keeps its order in a small FIFO.
// broadcast_midi_tick() drains both; a frame httpd refuses stays pending and is retried.
constexpr size_t kCcSlots = 16 * 128;
constexpr uint8_t kMaxCcFramesPerTick = 8;
constexpr size_t kMidiFifoLen = 64;
struct MidiFrame {
    uint8_t status, data1, data2;
};
std::atomic<uint8_t> cc_latest[kCcSlots];
std::atomic<bool> cc_pending{false};
std::atomic<uint16_t> cc_scan_start{0};
std::atomic<bool> midi_tick_busy{false};

QueueHandle_t midi_fifo() {
    static StaticQueue_t control;
    static uint8_t storage[kMidiFifoLen * sizeof(MidiFrame)];
    static QueueHandle_t handle = xQueueCreateStatic(kMidiFifoLen, sizeof(MidiFrame), storage, &control);
    return handle;
}

// True when the socket takes data within "wait_ms". A browser tab that stopped reading (frozen,
// hung, link gone without a reset) fills the TCP send buffer; a blocking send to it would then
// hold the single httpd task for the whole send timeout (5 s) - per frame, stalling every other
// request. Such a client is closed instead; a live editor reconnects by itself.
bool ws_writable(int fd, int wait_ms) {
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(fd, &writable);
    timeval timeout = {};
    timeout.tv_usec = wait_ms * 1000;
    return select(fd + 1, nullptr, &writable, nullptr, &timeout) > 0;
}

void broadcast_work(void *arg) {
    BroadcastWork *work = static_cast<BroadcastWork *>(arg);
    httpd_handle_t server = Feature::Web::handle();
    int client_fds[kMaxWsClients];
    size_t fd_count = kMaxWsClients;
    if (httpd_get_client_list(server, &fd_count, client_fds) == ESP_OK) {
        httpd_ws_frame_t frame = {};
        frame.type = HTTPD_WS_TYPE_TEXT;
        frame.payload = reinterpret_cast<uint8_t *>(work->json);
        frame.len = strlen(work->json);
        for (size_t i = 0; i < fd_count; ++i) {
            const int fd = client_fds[i];
            if (httpd_ws_get_fd_info(server, fd) == HTTPD_WS_CLIENT_WEBSOCKET &&
                (!ws_writable(fd, 50) || httpd_ws_send_frame_async(server, fd, &frame) != ESP_OK)) {
                // Browser reloads and link loss can invalidate a socket between enumeration
                // and send. Stop broadcasting to it.
                httpd_sess_trigger_close(server, fd);
            }
        }
    }
    std::atomic<bool> *pending = work->pending;
    heap_caps_free(work);
    if (pending != nullptr) pending->store(false);
}

// No browser connected -> nothing to send. Checked before allocating/queuing so idle
// broadcasts (every MIDI event, status ticks) cost no httpd ctrl-socket traffic.
bool has_ws_client(httpd_handle_t server) {
    int client_fds[kMaxWsClients];
    size_t fd_count = kMaxWsClients;
    if (httpd_get_client_list(server, &fd_count, client_fds) != ESP_OK) return false;
    for (size_t i = 0; i < fd_count; ++i) {
        if (httpd_ws_get_fd_info(server, client_fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) return true;
    }
    return false;
}
} // namespace

/**
 * @brief Broadcasts an already-serialized JSON text frame to every connected /ws client. Safe
 *        to call from any task (e.g. the USB-MIDI dispatch task) - a no-op if the web server
 *        isn't running yet. Returns false only when the frame was wanted but httpd's work
 *        queue (or memory) refused it, i.e. when a caller that cares should try again.
 */
inline bool broadcast_json(const char *json, std::atomic<bool> *pending = nullptr);

// Queues one frame for httpd's worker; no client check (callers that must not lose the frame
// to a momentary enumeration miss decide that themselves).
inline bool queue_broadcast(httpd_handle_t server, const char *json, std::atomic<bool> *pending) {
    if (pending != nullptr && pending->exchange(true)) return true;
    const size_t length = strlen(json);
    auto *work = static_cast<BroadcastWork *>(heap_caps_malloc(sizeof(BroadcastWork) + length + 1,
                                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (work == nullptr) {
        if (pending != nullptr) pending->store(false);
        return false;
    }
    work->pending = pending;
    work->json = reinterpret_cast<char *>(work + 1);
    memcpy(work->json, json, length + 1);
    if (httpd_queue_work(server, &broadcast_work, work) != ESP_OK) {
        heap_caps_free(work);
        if (pending != nullptr) pending->store(false);
        return false;
    }
    return true;
}

inline bool broadcast_json(const char *json, std::atomic<bool> *pending) {
    httpd_handle_t server = Feature::Web::handle();
    if (server == nullptr || !has_ws_client(server)) return true;
    return queue_broadcast(server, json, pending);
}

inline bool broadcast_midi_frame(httpd_handle_t server, uint8_t status, uint8_t data1, uint8_t data2) {
    const UsbMidiEvent event = from_transport(status, data1, data2);
    char json[256];
    if (event.toJson(json, sizeof(json), static_cast<uint32_t>(esp_timer_get_time() / 1000), "MIDI") <= 0) {
        return true; // nothing to send
    }
    return queue_broadcast(server, json, nullptr);
}

// httpd_get_client_list() can momentarily miss a session while the httpd task is busy. For
// the status ticks that only skips a frame; for MIDI it would silently throw a fader's final
// value away, so "a browser was connected a moment ago" still counts as connected.
inline bool midi_listeners_present(httpd_handle_t server) {
    static std::atomic<int64_t> last_seen_us{INT64_MIN / 2};
    const int64_t now = esp_timer_get_time();
    if (has_ws_client(server)) {
        last_seen_us.store(now, std::memory_order_relaxed);
        return true;
    }
    return now - last_seen_us.load(std::memory_order_relaxed) < 2000000;
}

/**
 * @brief Delivers queued MIDI events to the browser: first the FIFO (notes etc., in order),
 *        then the newest value of every control change (at most kMaxCcFramesPerTick per call,
 *        the rest next time). Anything httpd refuses stays pending for the next call. Called
 *        from app_main's 50 ms loop and right around every non-CC event.
 */
inline void broadcast_midi_tick() {
    if (midi_tick_busy.exchange(true, std::memory_order_acquire)) return; // another task is on it
    struct Unlock {
        ~Unlock() { midi_tick_busy.store(false, std::memory_order_release); }
    } unlock;

    httpd_handle_t server = Feature::Web::handle();
    const bool deliver = server != nullptr && midi_listeners_present(server); // else just discard
    QueueHandle_t fifo = midi_fifo();
    MidiFrame frame;
    while (xQueuePeek(fifo, &frame, 0) == pdTRUE) {
        if (deliver && !broadcast_midi_frame(server, frame.status, frame.data1, frame.data2)) return;
        xQueueReceive(fifo, &frame, 0);
    }

    if (!cc_pending.exchange(false, std::memory_order_acq_rel)) return;
    const uint16_t start = cc_scan_start.load(std::memory_order_relaxed);
    uint8_t sent = 0;
    for (size_t n = 0; n < kCcSlots; ++n) {
        const uint16_t slot = static_cast<uint16_t>((start + n) % kCcSlots);
        if (cc_latest[slot].load(std::memory_order_relaxed) == 0) continue;
        if (deliver && sent >= kMaxCcFramesPerTick) {
            cc_scan_start.store(slot, std::memory_order_relaxed); // continue here next tick
            cc_pending.store(true, std::memory_order_release);
            return;
        }
        const uint8_t packed = cc_latest[slot].exchange(0, std::memory_order_acq_rel);
        if (packed == 0 || !deliver) continue;
        if (!broadcast_midi_frame(server, static_cast<uint8_t>(0xB0 | (slot >> 7)), static_cast<uint8_t>(slot & 0x7F),
                                  static_cast<uint8_t>(packed & 0x7F))) {
            // httpd is busy: put the value back (unless a newer one arrived) and retry later.
            uint8_t none = 0;
            cc_latest[slot].compare_exchange_strong(none, packed, std::memory_order_acq_rel);
            cc_scan_start.store(slot, std::memory_order_relaxed);
            cc_pending.store(true, std::memory_order_release);
            return;
        }
        ++sent;
    }
}

/**
 * @brief Reports an incoming MIDI event to the browser (the {status,data1,data2} shape shared
 *        by every transport - see dispatch_midi()) so the web UI's MIDI log and knob display
 *        follow live. Control changes are coalesced (latest value wins, see cc_latest);
 *        everything else is queued in order and sent at once. Never blocks; safe to call
 *        from any task.
 */
inline void broadcast_midi_event(uint8_t status, uint8_t data1, uint8_t data2) {
    if ((status & 0xF0) == 0xB0) {
        cc_latest[((status & 0x0F) << 7) | (data1 & 0x7F)].store(static_cast<uint8_t>(0x80 | (data2 & 0x7F)),
                                                                 std::memory_order_relaxed);
        cc_pending.store(true, std::memory_order_release);
        return;
    }
    if (Feature::Web::handle() == nullptr) return;
    // Only enqueue here. This runs on usb_midi_task (2 KB stack, core 1); the tick that
    // actually serializes and hands frames to httpd (PSRAM malloc, httpd_queue_work ->
    // lwIP sendto, which waits for tcpip_thread on core 0) is app_main's 50 ms loop, so a
    // chord or fast run is no longer serialized behind one WebSocket hand-off per note.
    // Ordering is kept: broadcast_midi_tick() drains this FIFO before the coalesced CCs.
    const MidiFrame frame{status, data1, data2};
    xQueueSend(midi_fifo(), &frame, 0); // only drops if 64 events are already waiting
}

// The notes and pitch bends a browser holds on its connection. They end when that closes, however it does: the
// page was left, the computer sleeps, the network is gone.
struct HeldNotes {
    uint32_t bits[16][4] = {};
    uint16_t bent = 0; // channels

    static void track(httpd_req_t *req, uint8_t status, uint8_t note, uint8_t velocity) {
        const bool bend = (status & 0xF0) == 0xE0;
        const bool on = bend ? velocity != 64 || note != 0 : (status & 0xF0) == 0x90 && velocity > 0;
        if (req->sess_ctx == nullptr) {
            void *memory = on ? heap_caps_malloc(sizeof(HeldNotes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
            if (memory == nullptr) return;
            req->sess_ctx = new (memory) HeldNotes();
            req->free_ctx = &release;
        }
        auto &held = *static_cast<HeldNotes *>(req->sess_ctx);
        if (bend) {
            const auto channel = static_cast<uint16_t>(1u << (status & 0x0F));
            held.bent = static_cast<uint16_t>(on ? held.bent | channel : held.bent & ~channel);
            return;
        }
        uint32_t &word = held.bits[status & 0x0F][note / 32];
        const uint32_t bit = 1u << (note % 32);
        word = on ? word | bit : word & ~bit;
    }
    static void release(void *context) {
        auto *held = static_cast<HeldNotes *>(context);
        const auto send = [](uint8_t status, uint8_t data1, uint8_t data2) {
            dispatch_midi(status, data1, data2);
            Feature::Midi::played(status, data1, data2);
            broadcast_midi_event(status, data1, data2);
        };
        for (unsigned channel = 0; channel < 16; ++channel) {
            if ((held->bent >> channel) & 1u) send(static_cast<uint8_t>(0xE0 | channel), 0, 64);
            for (unsigned note = 0; note < 128; ++note)
                if ((held->bits[channel][note / 32] >> (note % 32)) & 1u)
                    send(static_cast<uint8_t>(0x80 | channel), static_cast<uint8_t>(note), 0);
        }
        heap_caps_free(held);
    }
};

/**
 * Broadcasts the playing Sampler voices' positions ("samplerPos", fractions 0..1 of the sample)
 * for the web editor's cursor - only while at least one voice plays. The browser hides the
 * cursor once these frames stop arriving, so no explicit "stopped" frame is needed.
 */
inline void broadcast_sampler_status_tick() {
    if (Feature::Web::handle() == nullptr) return;
    const uint8_t count = engine().samplerStatusCount();
    if (count == 0) return;

    static char json[1024];
    int offset = snprintf(json, sizeof(json), "{\"type\":\"samplerPos\",\"w\":[");
    bool anyPlaying = false;
    bool firstWidget = true;
    for (uint8_t i = 0; i < count && offset > 0 && static_cast<size_t>(offset) < sizeof(json); ++i) {
        char widget_id[24];
        float positions[SynthEngine::kMaxSamplerStatusVoices];
        uint8_t voices = 0;
        if (!engine().samplerStatusAt(i, widget_id, sizeof(widget_id), positions, &voices)) continue;
        bool firstVoice = true;
        for (uint8_t v = 0; v < voices && offset > 0 && static_cast<size_t>(offset) < sizeof(json); ++v) {
            if (positions[v] < 0.0f) continue;
            if (firstVoice) {
                offset += snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "%s[\"%s\",[",
                                   firstWidget ? "" : ",", widget_id);
                firstWidget = false;
            }
            offset += snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "%s%.5f",
                               firstVoice ? "" : ",", static_cast<double>(positions[v]));
            firstVoice = false;
            anyPlaying = true;
        }
        if (!firstVoice && offset > 0 && static_cast<size_t>(offset) < sizeof(json))
            offset += snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "]]");
    }
    if (anyPlaying && offset > 0 && static_cast<size_t>(offset) < sizeof(json)) {
        snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "]}");
        broadcast_json(json, &sampler_status_pending);
    }
}

/** Broadcasts live CV input values and CV device state at the UI refresh rate. */
inline void broadcast_cv_status_tick() {
    if (Feature::Web::handle() == nullptr) return;

    static char json[4096];
    int offset = snprintf(json, sizeof(json), "{\"type\":\"cvStatus\",\"w\":[");
    const uint16_t count = engine().cvStatusCount();
    if (count == 0) return;

    bool first = true;
    for (uint16_t i = 0; i < count && offset > 0 && static_cast<size_t>(offset) < sizeof(json); ++i) {
        char widget_id[24];
        bool found = true;
        bool is_input = false;
        float volts = 0.0f;
        if (!engine().cvStatusAt(i, widget_id, sizeof(widget_id), &found, &is_input, &volts) ||
            (!is_input && found)) continue;
        offset += is_input
            ? snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset),
                       "%s[\"%s\",%s,%.4f]", first ? "" : ",", widget_id,
                       found ? "true" : "false", static_cast<double>(volts))
            : snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset),
                       "%s[\"%s\",false]", first ? "" : ",", widget_id);
        first = false;
    }
    if (offset > 0 && static_cast<size_t>(offset) < sizeof(json)) {
        snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "]}");
        broadcast_json(json, &cv_status_pending);
    }
}

/**
 * Broadcasts the master clock with Play/Stop and the incoming MIDI clock ("masterClock") and the MIDI switches
 * ("midiSettings") when they changed: Play/Stop at once, a tempo that drifts or is turned at most once a second.
 */
inline void broadcast_clock_tick() {
    if (Feature::Web::handle() == nullptr) return;
    const auto &mc = synth::masterClock();
    const auto &transport = synth::transport();

    static int last_state = -1;
    static uint8_t ticks = 0;
    static float last_bpm = -1.0f, last_tempo = -1.0f, last_max_bpm = -1.0f;
    static bool last_round = false;
    static int last_cc = -2, last_channel = -2;
    const int state = transport.running() | transport.external() << 1 | transport.clockPresent() << 2;
    bool changed = state != last_state;
    if (++ticks >= 20) {
        ticks = 0;
        const float tempo = synth::masterTempo();
        changed = changed || mc.bpm != last_bpm || std::fabs(tempo - last_tempo) >= 0.1f || mc.maxBpm != last_max_bpm ||
                  mc.roundBpm != last_round || mc.midiCc != last_cc || mc.midiChannel != last_channel;
    }
    if (changed) {
        last_state = state;
        last_bpm = mc.bpm; last_tempo = synth::masterTempo(); last_max_bpm = mc.maxBpm; last_round = mc.roundBpm;
        last_cc = mc.midiCc; last_channel = mc.midiChannel;
        char json[256];
        if (synth::formatMasterClockJson(json, sizeof(json)) > 0) broadcast_json(json);
    }

    // Learned controllers for tempo and volume: the values they set, or where they have to go first (SoftTakeover.h).
    const auto &ds = synth::deviceSettings();
    const auto now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    const uint32_t moves = mc.takeover.moves() + ds.volumeTakeover.moves();
    const int tempo_direction = mc.takeover.direction(now_ms), volume_direction = ds.volumeTakeover.direction(now_ms);
    static uint32_t last_moves = 0;
    static int last_tempo_direction = 0, last_volume_direction = 0;
    if (moves != last_moves || tempo_direction != last_tempo_direction || volume_direction != last_volume_direction) {
        last_moves = moves;
        last_tempo_direction = tempo_direction;
        last_volume_direction = volume_direction;
        char json[128];
        snprintf(json, sizeof(json),
                 "{\"type\":\"controllers\",\"bpm\":%.2f,\"volume\":%.3f,\"tempoDirection\":%d,\"volumeDirection\":%d}",
                 static_cast<double>(mc.bpm), static_cast<double>(ds.volume), tempo_direction, volume_direction);
        broadcast_json(json);
    }

    static uint32_t last_programs = 0;
    if (programs::sequence() != last_programs) {
        last_programs = programs::sequence();
        broadcast_json("{\"type\":\"programsChanged\"}");
    }

    static int last_flags = -1;
    const int flags = Feature::Midi::flags() | Feature::Midi::program_channel() << 8;
    if (flags != last_flags) {
        if (last_flags >= 0) broadcast_json("{\"type\":\"midiSettings\"}");
        last_flags = flags;
    }
}

/**
 * @brief Periodic engine-status broadcast: "cpuLoad" (matches main.js's updateCpuLoadDisplay()/
 *        updateMemStatsDisplay() field names exactly - core0/core1/peakUs/budgetUs/underruns/
 *        midiDrops/sfVoices/ps*Kb/sys*Kb/...), "nodeCpu" (per-widget load, main.js's
 *        updateNodeCpuDisplay()) and, on change, "voicesCapped". Call roughly once a second
 *        from the main loop (see main.cpp) - a no-op if the web server isn't running. "underruns"
 *        is the true DMA-ring-ran-dry count (Feature::Synth::dma_underrun_count(), an actual
 *        audible click) - deliberately the only one of the two the browser UI shows, since a
 *        render-budget miss (the other field, "renderOverruns" = SynthEngine::
 *        renderOverrunCount(), kept in the JSON for tools/benchmark_synth.mjs but intentionally
 *        NOT surfaced in index.html/main.js/display_lvgl.hpp) is usually absorbed by the DMA
 *        ring's headroom without audible effect and was getting mistaken for one - see its own
 *        "Audio-Overrun" serial log for that diagnostic instead.
 */
inline void broadcast_status_tick() {
    if (Feature::Web::handle() == nullptr) return;

    static uint32_t last_preset_change_sequence = 0;
    const uint32_t preset_change_sequence = engine().presetChangeSequence();
    if (preset_change_sequence != last_preset_change_sequence) {
        last_preset_change_sequence = preset_change_sequence;
        static char preset_name[presetpaths::kMaxNameLen] = {};
        engine().readCurrentPresetName(preset_name, sizeof(preset_name));
        static char json[160];
        snprintf(json, sizeof(json), "{\"type\":\"presetChanged\",\"name\":\"%s\"}", preset_name);
        broadcast_json(json);
    }

    static uint32_t last_names_sequence = 1;
    const uint32_t names_sequence = presetnames::gNamesSequence.load();
    if (names_sequence != last_names_sequence) {
        last_names_sequence = names_sequence;
        broadcast_json("{\"type\":\"presetListChanged\"}");
    }

    static uint32_t last_voices_cap_id = 0;
    const uint32_t voices_cap_id = engine().voicesCapEventId();
    if (voices_cap_id != last_voices_cap_id) {
        last_voices_cap_id = voices_cap_id;
        char json[180];
        snprintf(json, sizeof(json), "{\"type\":\"voicesCapped\",\"requested\":%u,\"effective\":%u,\"reason\":\"%s\"}",
                 static_cast<unsigned>(engine().voicesCapRequested()), static_cast<unsigned>(engine().voicesCapEffective()),
                 engine().voicesCapReason() == 1 ? "cpu" : "psram");
        broadcast_json(json);
    }

    // Core 0 (Ethernet/USB/httpd/this task): generic FreeRTOS idle-task share, capped 0-100%.
    // Core 1 (the engine's render task, exclusive): audioCoreLoadPercent() - block-budget-based,
    // deliberately not replaced by the generic idle-task value since it can exceed 100% on a
    // real overrun (see SynthEngine::taskLoop).
    static int64_t previous_sample_us = 0;
    static uint32_t previous_idle_runtime = 0;
    const int64_t sample_us = esp_timer_get_time();
    const uint32_t idle_runtime = ulTaskGetIdleRunTimeCounterForCore(0);
    float core0_load = 0.0f;
    if (previous_sample_us != 0) {
        const uint32_t idle_delta = idle_runtime - previous_idle_runtime;
        const int64_t total_delta = sample_us - previous_sample_us;
        if (total_delta > 0) {
            core0_load = 100.0f * (1.0f - static_cast<float>(idle_delta) / static_cast<float>(total_delta));
            if (core0_load < 0.0f) core0_load = 0.0f;
            if (core0_load > 100.0f) core0_load = 100.0f;
        }
    }
    static configRUN_TIME_COUNTER_TYPE previous_task_runtime[3] = {};
    const char *task_names[] = {"taskLVGL", "httpd", "main"};
    float task_load[3] = {};
    for (size_t i = 0; i < 3; ++i) {
        const TaskHandle_t task = xTaskGetHandle(task_names[i]);
        if (task == nullptr) continue;
        TaskStatus_t status{};
        vTaskGetInfo(task, &status, pdFALSE, eInvalid);
        if (previous_sample_us != 0 && sample_us > previous_sample_us)
            task_load[i] = 100.0f * static_cast<float>(status.ulRunTimeCounter - previous_task_runtime[i]) /
                           static_cast<float>(sample_us - previous_sample_us);
        previous_task_runtime[i] = status.ulRunTimeCounter;
    }
    previous_idle_runtime = idle_runtime;
    previous_sample_us = sample_us;

    constexpr float kBlockBudgetUs = 1000000.0f * static_cast<float>(synth::kBlockSize) / static_cast<float>(synth::kSampleRate);
    const unsigned long ps_free_kb = static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    const unsigned long ps_total_kb = static_cast<unsigned long>(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024);
    const unsigned long sys_free_kb = static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    const unsigned long sys_total_kb = static_cast<unsigned long>(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024);

    const memorydiag::HeapSnapshot memory = memorydiag::snapshot();
    memorydiag::State memory_state;
    memorydiag::read(memory_state);
    const SynthEngine::TimingSnapshot timing = engine().consumeTimingSnapshot();
    const SynthEngine::MidiVoiceUsageSnapshot voices = engine().midiVoiceUsage();
    const SynthEngine::PhaseSnapshot phases = engine().phaseSnapshot();
    const SynthEngine::BlockStatsSnapshot stats = engine().blockStatsSnapshot();

    // Status tick runs on app_main's small stack. Keep both large JSON
    // staging buffers in BSS; placing this one beside node_cpu_json on the
    // stack caused an immediate stack-protection reset loop.
    static char json[1536];
    const int json_length = snprintf(json, sizeof(json),
             "{\"type\":\"cpuLoad\",\"core0\":%.1f,\"core1\":%.1f,"
             "\"tasks\":{\"lvgl\":%.1f,\"httpd\":%.1f,\"main\":%.1f},\"peakUs\":%lu,\"budgetUs\":%lu,"
             "\"p50Us\":%lu,\"p95Us\":%lu,\"p99Us\":%lu,\"timingSamples\":%lu,"
             "\"underruns\":%lu,\"renderOverruns\":%lu,\"clipped\":%lu,\"midiDrops\":%lu,\"sfVoices\":%u,"
             "\"psFreeKb\":%lu,\"psTotalKb\":%lu,\"sysFreeKb\":%lu,\"sysTotalKb\":%lu,"
             "\"sysLargestKb\":%lu,\"sysMinKb\":%lu,\"psLargestKb\":%lu,\"psMinKb\":%lu,"
             "\"synthStackHwmBytes\":%lu,\"reloadGeneration\":%lu,\"reloadPhase\":%u,"
             "\"voiceActive\":%u,\"voiceMax\":%u,\"voiceCapRequested\":%u,\"voiceCapEffective\":%u,"
             "\"phases\":{\"activity\":%.2f,\"render\":%.2f,\"output\":%.2f},"
             "\"fm\":{\"pitchConst\":%lu,\"pitchAudio\":%lu,\"tuneConst\":%lu,\"tuneAudio\":%lu,"
             "\"ampConst\":%lu,\"ampAudio\":%lu,\"ampZero\":%lu,\"silent\":%lu,"
             "\"gainConverged\":%lu,\"modActive\":%lu,\"feedbackActive\":%lu,\"superSawActive\":%lu},"
             "\"dx\":{\"holding\":%lu,\"ramping\":%lu,\"boundary\":%lu,\"shapeConfigured\":%lu},"
             "\"instances\":{\"total\":%lu,\"rendered\":%lu,\"idleForced\":%lu}}",
             static_cast<double>(core0_load), static_cast<double>(engine().audioCoreLoadPercent()),
             static_cast<double>(task_load[0]), static_cast<double>(task_load[1]), static_cast<double>(task_load[2]),
             static_cast<unsigned long>(timing.peakUs), static_cast<unsigned long>(kBlockBudgetUs),
             static_cast<unsigned long>(timing.p50Us), static_cast<unsigned long>(timing.p95Us),
             static_cast<unsigned long>(timing.p99Us), static_cast<unsigned long>(timing.sampleCount),
             static_cast<unsigned long>(dma_underrun_count()), static_cast<unsigned long>(engine().renderOverrunCount()),
             static_cast<unsigned long>(engine().clippedSampleCount()),
             static_cast<unsigned long>(engine().midiDropCount()
#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
                                        + Feature::MIDI::rx_drop_count()
#endif
                                        ),
             engine().activeSoundFontVoices(), ps_free_kb, ps_total_kb, sys_free_kb, sys_total_kb,
             static_cast<unsigned long>(memory.internalLargest / 1024), static_cast<unsigned long>(memory.internalMinimum / 1024),
             static_cast<unsigned long>(memory.psramLargest / 1024), static_cast<unsigned long>(memory.psramMinimum / 1024),
             static_cast<unsigned long>(memory.synthStackHighWaterBytes), static_cast<unsigned long>(memory_state.generation),
             static_cast<unsigned>(memory_state.phase), static_cast<unsigned>(voices.active),
             static_cast<unsigned>(voices.maximum), static_cast<unsigned>(engine().voicesCapRequested()),
             static_cast<unsigned>(engine().voicesCapEffective()), static_cast<double>(phases.activityPercent),
             static_cast<double>(phases.renderPercent), static_cast<double>(phases.outputPercent),
             static_cast<unsigned long>(stats.fmPitchConstant), static_cast<unsigned long>(stats.fmPitchAudioRate),
             static_cast<unsigned long>(stats.fmTuneConstant), static_cast<unsigned long>(stats.fmTuneAudioRate),
             static_cast<unsigned long>(stats.fmAmpConstant), static_cast<unsigned long>(stats.fmAmpAudioRate),
             static_cast<unsigned long>(stats.fmAmpConstantZero), static_cast<unsigned long>(stats.fmSilentSkipped),
             static_cast<unsigned long>(stats.fmGainConverged), static_cast<unsigned long>(stats.fmModActive),
             static_cast<unsigned long>(stats.fmFeedbackActive), static_cast<unsigned long>(stats.fmSuperSawActive),
             static_cast<unsigned long>(stats.dxHolding),
             static_cast<unsigned long>(stats.dxRamping), static_cast<unsigned long>(stats.dxBoundary),
             static_cast<unsigned long>(stats.dxShapeConfigured), static_cast<unsigned long>(stats.instancesTotal),
             static_cast<unsigned long>(stats.instancesRendered),
             static_cast<unsigned long>(stats.instancesRenderedWhileIdle));
    if (json_length > 0 && static_cast<size_t>(json_length) < sizeof(json)) broadcast_json(json, &cpu_status_pending);

    static char node_cpu_json[1536];
    int offset = snprintf(node_cpu_json, sizeof(node_cpu_json), "{\"type\":\"nodeCpu\",\"w\":[");
    const uint16_t widget_load_count = engine().widgetLoadCount();
    bool first = true;
    for (uint16_t i = 0; i < widget_load_count && offset > 0 && static_cast<size_t>(offset) < sizeof(node_cpu_json); ++i) {
        char widget_id[24];
        float widget_percent = 0.0f;
        if (!engine().widgetLoadAt(i, widget_id, sizeof(widget_id), &widget_percent)) continue;
        const float edge_percent = engine().widgetEdgeLoadPercentAt(i);
        offset += snprintf(node_cpu_json + offset, sizeof(node_cpu_json) - static_cast<size_t>(offset),
                            "%s[\"%s\",%.1f,%.1f]", first ? "" : ",", widget_id,
                            static_cast<double>(widget_percent), static_cast<double>(edge_percent));
        first = false;
    }
    if (offset > 0 && static_cast<size_t>(offset) < sizeof(node_cpu_json)) {
        snprintf(node_cpu_json + offset, sizeof(node_cpu_json) - static_cast<size_t>(offset), "]}");
        broadcast_json(node_cpu_json, &node_status_pending);
    }

}

namespace {

// ---- request helpers (adapted from JoLa-EspressynthP4's web/WebServer.cpp) ----

bool extract_query_param(httpd_req_t *req, const char *key, char *out_decoded, size_t out_size) {
    char query[256];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return false;
    char encoded[kMaxPathLen];
    if (httpd_query_key_value(query, key, encoded, sizeof(encoded)) != ESP_OK) return false;
    presetpaths::urlDecode(encoded, out_decoded, out_size);
    return true;
}

bool extract_preset_name_param(httpd_req_t *req, char *out_name, size_t out_size) {
    return extract_query_param(req, "name", out_name, out_size);
}

bool is_safe_rel_path(const char *path) {
    if (path == nullptr) return false;
    if (strstr(path, "..") != nullptr) return false;
    if (path[0] == '/' || path[0] == '\\') return false;
    for (const char *p = path; *p != '\0'; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == '\\' || c < 0x20) return false;
    }
    return true;
}

bool is_safe_bare_name(const char *name) {
    if (name == nullptr || name[0] == '\0') return false;
    const size_t len = strlen(name);
    if (len >= 128) return false;
    if (name[0] == '.') return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c == '/' || c == '\\' || c == '"' || c < 0x20) return false;
    }
    return true;
}

// Streams `file` to `req` in chunks, then closes it. Buffer is MALLOC_CAP_INTERNAL, not
// PSRAM-preferred like a generic file server might use - LittleFS's lfs_bd_read() bypasses its
// own cache for large, block-aligned reads and has esp_partition_read() write straight into
// this buffer while the flash cache is disabled; ESP-IDF asserts the calling task's *stack* is
// entirely internal RAM at that point (see Feature::Web's static_file_handler for the identical
// hazard), and a buffer the cache-disabled DMA/read path itself writes into needs the same care.
esp_err_t stream_file_chunked(httpd_req_t *req, FILE *file) {
    constexpr size_t kBufferSize = 2048; // leave internal RAM for SDIO/TCP packets
    auto *buffer = static_cast<char *>(heap_caps_malloc(kBufferSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (buffer == nullptr) {
        fclose(file);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    esp_err_t result = ESP_OK;
    size_t bytes_read;
    while ((bytes_read = fread(buffer, 1, kBufferSize, file)) > 0) {
        if (httpd_resp_send_chunk(req, buffer, bytes_read) != ESP_OK) {
            result = ESP_FAIL;
            break;
        }
    }
    if (result == ESP_OK) {
        httpd_resp_send_chunk(req, nullptr, 0);
    }
    heap_caps_free(buffer);
    fclose(file);
    return result;
}

enum class ExplorerVolume { Flash, Sd };

ExplorerVolume explorer_volume_from_request(httpd_req_t *req) {
    char volume[16] = {};
    extract_query_param(req, "volume", volume, sizeof(volume));
    return strcmp(volume, "sd") == 0 ? ExplorerVolume::Sd : ExplorerVolume::Flash;
}

bool explorer_volume_available(ExplorerVolume volume) {
    return volume == ExplorerVolume::Flash || Feature::SDCard::is_mounted();
}

const char *explorer_volume_base_path(ExplorerVolume volume) {
    return volume == ExplorerVolume::Sd ? Feature::SDCard::MOUNT_POINT : Feature::LittleFS::MOUNT_POINT;
}

// Builds "<selected volume base path>[/relPath]". The client selects only a fixed volume ID;
// it can never supply a mount path.
void build_storage_path(ExplorerVolume volume, const char *rel_path, char *out, size_t out_size) {
    if (rel_path == nullptr || rel_path[0] == '\0') {
        snprintf(out, out_size, "%s", explorer_volume_base_path(volume));
    } else {
        snprintf(out, out_size, "%s/%s", explorer_volume_base_path(volume), rel_path);
    }
}

// ---- /api/files/* (file explorer) ----

esp_err_t files_list_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    const ExplorerVolume volume = explorer_volume_from_request(req);
    if (!explorer_volume_available(volume)) {
        httpd_resp_sendstr(req, "{\"available\":false,\"dir\":\"\",\"entries\":[]}");
        return ESP_OK;
    }

    char dir[kMaxPathLen] = {};
    extract_query_param(req, "dir", dir, sizeof(dir));
    if (!is_safe_rel_path(dir)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid dir");
        return ESP_FAIL;
    }

    char fs_dir[kMaxPathLen + 16];
    build_storage_path(volume, dir, fs_dir, sizeof(fs_dir));

    DIR *d = opendir(fs_dir);
    if (d == nullptr) {
        httpd_resp_sendstr(req, "{\"dir\":\"\",\"entries\":[]}");
        return ESP_OK;
    }

    constexpr size_t kBufSize = 8192;
    auto *json = static_cast<char *>(heap_caps_malloc(kBufSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (json == nullptr) {
        closedir(d);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    int offset = snprintf(json, kBufSize, "{\"dir\":\"%s\",\"entries\":[", dir);
    bool first = true;
    struct dirent *entry;
    while ((entry = readdir(d)) != nullptr && offset > 0 && static_cast<size_t>(offset) < kBufSize) {
        const char *fname = entry->d_name;
        if (fname[0] == '.') continue; // hidden/marker files (e.g. presets/.last)

        char entry_path[kMaxPathLen + 16 + 256];
        snprintf(entry_path, sizeof(entry_path), "%s/%s", fs_dir, fname);
        struct stat st;
        if (stat(entry_path, &st) != 0) continue;
        const bool is_dir = S_ISDIR(st.st_mode);

        offset += snprintf(json + offset, kBufSize - static_cast<size_t>(offset),
                            "%s{\"name\":\"%s\",\"isDir\":%s,\"size\":%lu}", first ? "" : ",", fname,
                            is_dir ? "true" : "false", static_cast<unsigned long>(st.st_size));
        first = false;
    }
    closedir(d);

    if (offset > 0 && static_cast<size_t>(offset) < kBufSize) {
        snprintf(json + offset, kBufSize - static_cast<size_t>(offset), "]}");
        httpd_resp_sendstr(req, json);
    } else {
        httpd_resp_sendstr(req, "{\"dir\":\"\",\"entries\":[]}");
    }
    heap_caps_free(json);
    return ESP_OK;
}

// Cache for the file-explorer's storage-usage panel - esp_littlefs_info()/esp_vfs_fat_info()
// walk the whole filesystem to compute free space, expensive enough to matter if polled on
// every navigation/upload/delete/rename. Serves a couple-seconds-old answer instead of
// re-scanning every time.
struct FsInfoCache {
    bool valid = false;
    uint64_t total = 0;
    uint64_t used = 0;
    int64_t timestamp_us = 0;
};
FsInfoCache fs_info_cache[2]; // index: ExplorerVolume::Flash=0, Sd=1
constexpr int64_t kFsInfoCacheTtlUs = 3'000'000; // 3s

void build_files_info_json(ExplorerVolume volume, const char *volume_str, char *json, size_t json_size) {
    if (!explorer_volume_available(volume)) {
        snprintf(json, json_size,
                 "{\"type\":\"filesInfo\",\"volume\":\"%s\",\"available\":false,\"totalBytes\":0,\"usedBytes\":0,"
                 "\"freeBytes\":0}",
                 volume_str);
        return;
    }

    FsInfoCache &cache = fs_info_cache[volume == ExplorerVolume::Sd ? 1 : 0];
    const int64_t now_us = esp_timer_get_time();
    if (!cache.valid || (now_us - cache.timestamp_us) > kFsInfoCacheTtlUs) {
        uint64_t total = 0;
        uint64_t used = 0;
        if (volume == ExplorerVolume::Flash) {
            size_t lfs_total = 0;
            size_t lfs_used = 0;
            if (esp_littlefs_info(Feature::LittleFS::PARTITION_LABEL, &lfs_total, &lfs_used) != ESP_OK) {
                snprintf(json, json_size,
                         "{\"type\":\"filesInfo\",\"volume\":\"%s\",\"available\":false,\"totalBytes\":0,"
                         "\"usedBytes\":0,\"freeBytes\":0}",
                         volume_str);
                return;
            }
            total = lfs_total;
            used = lfs_used;
        } else {
            uint64_t fat_total = 0;
            uint64_t fat_free = 0;
            if (esp_vfs_fat_info(Feature::SDCard::MOUNT_POINT, &fat_total, &fat_free) != ESP_OK) {
                snprintf(json, json_size,
                         "{\"type\":\"filesInfo\",\"volume\":\"%s\",\"available\":true,\"totalBytes\":0,"
                         "\"usedBytes\":0,\"freeBytes\":0}",
                         volume_str);
                return;
            }
            total = fat_total;
            used = total > fat_free ? total - fat_free : 0;
        }
        cache.total = total;
        cache.used = used;
        cache.timestamp_us = now_us;
        cache.valid = true;
    }

    snprintf(json, json_size,
             "{\"type\":\"filesInfo\",\"volume\":\"%s\",\"available\":true,\"totalBytes\":%" PRIu64
             ",\"usedBytes\":%" PRIu64 ",\"freeBytes\":%" PRIu64 "}",
             volume_str, cache.total, cache.used, cache.total - cache.used);
}

esp_err_t files_upload_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    const ExplorerVolume volume = explorer_volume_from_request(req);
    if (!explorer_volume_available(volume)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "volume unavailable");
        return ESP_FAIL;
    }

    char dir[kMaxPathLen] = {};
    extract_query_param(req, "dir", dir, sizeof(dir));
    char name[128] = {};
    extract_query_param(req, "name", name, sizeof(name));
    if (!is_safe_rel_path(dir) || !is_safe_bare_name(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid path");
        return ESP_FAIL;
    }
    if (req->content_len == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    size_t total = 0;
    size_t used = 0;
    if (volume == ExplorerVolume::Flash &&
        esp_littlefs_info(Feature::LittleFS::PARTITION_LABEL, &total, &used) == ESP_OK) {
        const size_t free_bytes = total > used ? total - used : 0;
        if (free_bytes < kUploadSafetyMarginBytes || req->content_len > free_bytes - kUploadSafetyMarginBytes) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not enough space");
            return ESP_FAIL;
        }
    }

    char rel_path[kMaxPathLen + 128];
    if (dir[0] == '\0') {
        snprintf(rel_path, sizeof(rel_path), "%s", name);
    } else {
        snprintf(rel_path, sizeof(rel_path), "%s/%s", dir, name);
    }
    char fs_path[kMaxPathLen + 128 + 16];
    build_storage_path(volume, rel_path, fs_path, sizeof(fs_path));

    FILE *file = fopen(fs_path, "wb");
    if (file == nullptr) {
        ESP_LOGE(WEB_API_TAG, "%s could not be opened for writing", fs_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not open file");
        return ESP_FAIL;
    }

    // Streamed straight to disk (unlike preset_post_handler's malloc-the-whole-body approach) -
    // uploaded files (WAV samples, SF2 banks) can be several MB, too large to buffer wholesale.
    char buffer[2048];
    size_t received = 0;
    bool write_error = false;
    while (received < req->content_len) {
        int to_read = static_cast<int>(req->content_len - received);
        if (to_read > static_cast<int>(sizeof(buffer))) to_read = static_cast<int>(sizeof(buffer));
        int ret = httpd_req_recv(req, buffer, to_read);
        if (ret <= 0) {
            write_error = true;
            break;
        }
        if (fwrite(buffer, 1, static_cast<size_t>(ret), file) != static_cast<size_t>(ret)) {
            write_error = true;
            break;
        }
        received += static_cast<size_t>(ret);
    }
    fclose(file);

    if (write_error) {
        unlink(fs_path); // don't leave a truncated/partial file behind
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "upload failed");
        return ESP_FAIL;
    }

    presetnames::namesChanged(fs_path);
    httpd_resp_sendstr(req, "{\"saved\":true}");
    return ESP_OK;
}

esp_err_t files_delete_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    const ExplorerVolume volume = explorer_volume_from_request(req);
    if (!explorer_volume_available(volume)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "volume unavailable");
        return ESP_FAIL;
    }

    char rel_path[kMaxPathLen] = {};
    if (!extract_query_param(req, "path", rel_path, sizeof(rel_path)) || !is_safe_rel_path(rel_path) ||
        rel_path[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid path");
        return ESP_FAIL;
    }

    char fs_path[kMaxPathLen + 16];
    build_storage_path(volume, rel_path, fs_path, sizeof(fs_path));

    struct stat st;
    if (stat(fs_path, &st) != 0 || S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a file");
        return ESP_FAIL;
    }
    if (unlink(fs_path) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not delete file");
        return ESP_FAIL;
    }
    paramjournal::forget(fs_path); // a deleted preset must not leave journaled values behind
    presetnames::namesChanged(nullptr);
    httpd_resp_sendstr(req, "{\"deleted\":true}");
    return ESP_OK;
}

// Streams a file's raw bytes back - used by the browser-side (JS reference) synth engine to
// fetch .sf2/.wav sample data it can't play natively, unlike the on-device C++ engine which
// reads straight off the filesystem. Same volume/path resolution as the other /api/files/*
// handlers.
esp_err_t files_download_handler(httpd_req_t *req) {
    const ExplorerVolume volume = explorer_volume_from_request(req);
    if (!explorer_volume_available(volume)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "volume unavailable");
        return ESP_FAIL;
    }

    char rel_path[kMaxPathLen] = {};
    if (!extract_query_param(req, "path", rel_path, sizeof(rel_path)) || !is_safe_rel_path(rel_path) ||
        rel_path[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid path");
        return ESP_FAIL;
    }

    char fs_path[kMaxPathLen + 16];
    build_storage_path(volume, rel_path, fs_path, sizeof(fs_path));

    struct stat st;
    if (stat(fs_path, &st) != 0 || S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "file not found");
        return ESP_FAIL;
    }

    FILE *file = fopen(fs_path, "rb");
    if (file == nullptr) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "file not found");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    return stream_file_chunked(req, file);
}

esp_err_t files_rename_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    const ExplorerVolume volume = explorer_volume_from_request(req);
    if (!explorer_volume_available(volume)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "volume unavailable");
        return ESP_FAIL;
    }

    char rel_path[kMaxPathLen] = {};
    char new_name[128] = {};
    if (!extract_query_param(req, "path", rel_path, sizeof(rel_path)) || !is_safe_rel_path(rel_path) ||
        rel_path[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid path");
        return ESP_FAIL;
    }
    extract_query_param(req, "newName", new_name, sizeof(new_name));
    if (!is_safe_bare_name(new_name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid name");
        return ESP_FAIL;
    }

    char fs_path[kMaxPathLen + 16];
    build_storage_path(volume, rel_path, fs_path, sizeof(fs_path));

    struct stat st;
    if (stat(fs_path, &st) != 0 || S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a file");
        return ESP_FAIL;
    }

    // Rename stays within the same directory as the source - a plain-name swap, not a move.
    char rel_dir[kMaxPathLen];
    snprintf(rel_dir, sizeof(rel_dir), "%s", rel_path);
    char *last_slash = strrchr(rel_dir, '/');
    char new_rel_path[kMaxPathLen + 128];
    if (last_slash != nullptr) {
        *last_slash = '\0';
        snprintf(new_rel_path, sizeof(new_rel_path), "%s/%s", rel_dir, new_name);
    } else {
        snprintf(new_rel_path, sizeof(new_rel_path), "%s", new_name);
    }

    char new_fs_path[kMaxPathLen + 128 + 16];
    build_storage_path(volume, new_rel_path, new_fs_path, sizeof(new_fs_path));

    struct stat existing;
    if (stat(new_fs_path, &existing) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "target already exists");
        return ESP_FAIL;
    }
    if (rename(fs_path, new_fs_path) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not rename file");
        return ESP_FAIL;
    }
    presetnames::namesChanged(new_fs_path);
    httpd_resp_sendstr(req, "{\"renamed\":true}");
    return ESP_OK;
}

// ---- /api/preset, /api/presets ----

esp_err_t preset_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");

    char raw_name[presetpaths::kMaxNameLen] = {};
    const bool has_name_param = extract_preset_name_param(req, raw_name, sizeof(raw_name));

    char resolved_path[kMaxPathLen];
    char resolved_name[presetpaths::kMaxNameLen] = {};
    if (has_name_param && presetpaths::isSafeName(raw_name)) {
        presetpaths::pathForName(raw_name, resolved_path, sizeof(resolved_path));
        snprintf(resolved_name, sizeof(resolved_name), "%s", raw_name);
    } else {
        presetpaths::resolveActivePath(resolved_path, sizeof(resolved_path), resolved_name, sizeof(resolved_name));
    }

    // Lets the browser learn which preset this is in the same round trip.
    httpd_resp_set_hdr(req, "X-Preset-Name", resolved_name);

    // A save still parked in PSRAM (deferred flash write) is the current state, not the file.
    {
        size_t pending_size = 0;
        char *pending = presetcache::copyPending(resolved_path, pending_size);
        if (pending != nullptr) {
            httpd_resp_set_type(req, "application/json");
            const esp_err_t sent = httpd_resp_send(req, pending, static_cast<ssize_t>(pending_size));
            heap_caps_free(pending);
            return sent;
        }
    }

    FILE *file = fopen(resolved_path, "rb");
    if (file == nullptr) {
        httpd_resp_sendstr(req, kEmptyPresetJson);
        return ESP_OK;
    }
    return stream_file_chunked(req, file);
}

esp_err_t preset_select_handler(httpd_req_t *req) {
    char raw_name[presetpaths::kMaxNameLen] = {};
    const bool has_name_param = extract_preset_name_param(req, raw_name, sizeof(raw_name));
    if (has_name_param && !presetpaths::isSafeName(raw_name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset name");
        return ESP_FAIL;
    }

    char preset_path[kMaxPathLen] = {};
    if (has_name_param) {
        presetpaths::pathForName(raw_name, preset_path, sizeof(preset_path));
    } else {
        snprintf(preset_path, sizeof(preset_path), "%s", presetpaths::unnamedPath());
    }
    // Preset change: the previous preset's deferred save goes to flash now, at the latest.
    presetcache::flushAll();
    struct stat preset_stat = {};
    if (stat(preset_path, &preset_stat) != 0 || S_ISDIR(preset_stat.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "preset not found");
        return ESP_FAIL;
    }

    const bool queued = has_name_param ? Feature::Synth::request_preset_name(raw_name)
                                       : Feature::Synth::request_current_preset();
    if (!queued) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "preset reload unavailable");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"selected\":true}");
    return ESP_OK;
}

// ---- MCP proxy: POST /mcp, POST /api/mcp/reply -------------------------------------------------
// The device answers no MCP request itself. A request is handed to the web editor that registered
// as executor over its WebSocket ("mcpHello"), and the editor's answer comes back as a plain POST
// (/api/mcp/reply - no 8 KiB WebSocket frame limit). esp_http_server runs handlers one after the
// other, so /mcp becomes an async request: its handler returns at once and a short-lived task waits
// for the editor and sends the response.
namespace mcp {
constexpr size_t kMaxPending = 4;
constexpr size_t kMaxRequestBytes = 64 * 1024;
constexpr size_t kMaxReplyBytes = 256 * 1024;
constexpr uint32_t kTimeoutMs = 30000;

struct Pending {
    bool used = false;
    uint32_t id = 0;
    httpd_req_t *request = nullptr;
    char *idJson = nullptr; // the JSON-RPC id of the request, for error answers
    SemaphoreHandle_t done = nullptr;
    char *reply = nullptr;
    size_t replyLen = 0;
};

std::atomic<int> executor_fd{-1};
char session[33] = ""; // secret the executor must send with its replies
Pending pending[kMaxPending];
uint32_t next_id = 0;
SemaphoreHandle_t table_lock = nullptr;

bool init_lock() {
    if (table_lock == nullptr) table_lock = xSemaphoreCreateMutex();
    return table_lock != nullptr;
}

void random_hex(char *out, size_t hex_chars) {
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    for (size_t i = 0; i < hex_chars / 2 && i < sizeof(bytes); ++i) snprintf(out + i * 2, 3, "%02x", bytes[i]);
    out[hex_chars] = 0;
}

// Makes the token the first time MCP is switched on (or when asked to).
void ensure_token(bool regenerate) {
    auto &ds = synth::deviceSettings();
    if (regenerate || strlen(ds.mcpToken) != 32) random_hex(ds.mcpToken, 32);
}

bool token_ok(httpd_req_t *req) {
    const auto &ds = synth::deviceSettings();
    if (strlen(ds.mcpToken) != 32) return false;
    char header[96] = {};
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) != ESP_OK) return false;
    if (strncmp(header, "Bearer ", 7) != 0 || strlen(header + 7) != 32) return false;
    uint8_t diff = 0; // compares all characters, no early exit
    for (size_t i = 0; i < 32; ++i) diff |= static_cast<uint8_t>(header[7 + i] ^ ds.mcpToken[i]);
    return diff == 0;
}

// JSON-RPC error answer ("idJson" is the request's id as JSON text, nullptr = null).
esp_err_t send_error(httpd_req_t *req, const char *idJson, int code, const char *message) {
    char body[320];
    snprintf(body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":%d,\"message\":\"%s\"}}",
             idJson != nullptr ? idJson : "null", code, message);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

char *read_body(httpd_req_t *req, size_t maxBytes, size_t &len) {
    len = 0;
    if (req->content_len == 0 || req->content_len > maxBytes) return nullptr;
    char *body = static_cast<char *>(heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body == nullptr) return nullptr;
    size_t received = 0;
    while (received < req->content_len) {
        const int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (ret <= 0) {
            heap_caps_free(body);
            return nullptr;
        }
        received += static_cast<size_t>(ret);
    }
    body[received] = 0;
    len = received;
    return body;
}

bool executor_present(httpd_handle_t server) {
    const int fd = executor_fd.load();
    return fd >= 0 && httpd_ws_get_fd_info(server, fd) == HTTPD_WS_CLIENT_WEBSOCKET;
}

// The editor's WebSocket sits idle while the MCP client opens connections of its own; with
// lru_purge_enable httpd would close that "oldest" socket once the socket slots run out.
void keep_executor_alive(httpd_handle_t server) {
    const int fd = executor_fd.load();
    if (fd >= 0) httpd_sess_update_lru_counter(server, fd);
}

// Sends {"type":"mcpRequest","id":N,"rpc":<raw JSON-RPC text>} to the executor. False when nobody listens.
// Runs in the httpd task like every other WebSocket send, so frames never interleave.
bool forward_to_executor(httpd_handle_t server, uint32_t id, const char *rpc, size_t rpcLen) {
    if (!executor_present(server)) return false;
    const int fd = executor_fd.load();
    if (!ws_writable(fd, 200)) { // the tab stopped reading: drop it, the editor reconnects
        httpd_sess_trigger_close(server, fd);
        executor_fd.store(-1);
        return false;
    }
    keep_executor_alive(server);
    const size_t total = rpcLen + 64;
    char *text = static_cast<char *>(heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (text == nullptr) return false;
    const int head = snprintf(text, total, "{\"type\":\"mcpRequest\",\"id\":%u,\"rpc\":", static_cast<unsigned>(id));
    memcpy(text + head, rpc, rpcLen);
    text[head + rpcLen] = '}';
    httpd_ws_frame_t frame = {};
    frame.type = HTTPD_WS_TYPE_TEXT;
    frame.payload = reinterpret_cast<uint8_t *>(text);
    frame.len = static_cast<size_t>(head) + rpcLen + 1;
    const bool sent = httpd_ws_send_frame_async(server, fd, &frame) == ESP_OK;
    heap_caps_free(text);
    if (!sent) { // a partly sent frame leaves the stream unusable
        httpd_sess_trigger_close(server, fd);
        executor_fd.store(-1);
    }
    return sent;
}

void release_slot(Pending &slot) {
    if (slot.idJson != nullptr) cJSON_free(slot.idJson);
    if (slot.reply != nullptr) heap_caps_free(slot.reply);
    if (slot.done != nullptr) vSemaphoreDelete(slot.done);
    xSemaphoreTake(table_lock, portMAX_DELAY);
    slot = Pending{};
    xSemaphoreGive(table_lock);
}

// Waits for the editor's answer and finishes the HTTP response of an async /mcp request.
void wait_task(void *arg) {
    Pending &slot = *static_cast<Pending *>(arg);
    const bool answered = xSemaphoreTake(slot.done, pdMS_TO_TICKS(kTimeoutMs)) == pdTRUE;
    xSemaphoreTake(table_lock, portMAX_DELAY);
    char *reply = answered ? slot.reply : nullptr;
    const size_t replyLen = slot.replyLen;
    slot.id = 0; // late replies find no slot any more
    xSemaphoreGive(table_lock);
    httpd_req_t *request = slot.request;
    if (reply != nullptr) {
        httpd_resp_set_type(request, "application/json");
        httpd_resp_send(request, reply, static_cast<ssize_t>(replyLen));
    } else {
        send_error(request, slot.idJson, -32000,
                   "The editor did not answer in time. Check that the editor tab is open and not blocked by a dialog.");
    }
    httpd_req_async_handler_complete(request);
    release_slot(slot);
    vTaskDelete(nullptr);
}
} // namespace mcp

esp_err_t mcp_post_handler(httpd_req_t *req) {
    auto &ds = synth::deviceSettings();
    if (!ds.mcpEnabled) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "MCP is switched off in the device settings");
        return ESP_FAIL;
    }
    if (!mcp::token_ok(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
        httpd_resp_sendstr(req, "missing or wrong token");
        return ESP_OK;
    }
    size_t len = 0;
    char *body = mcp::read_body(req, mcp::kMaxRequestBytes, len);
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid request size");
        return ESP_FAIL;
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        heap_caps_free(body);
        return mcp::send_error(req, nullptr, -32700, "Parse error: send one JSON-RPC object");
    }
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    char *id_json = id_item != nullptr ? cJSON_PrintUnformatted(id_item) : nullptr;
    cJSON_Delete(root);
    httpd_handle_t server = req->handle;
    mcp::init_lock();

    if (id_json == nullptr) { // notification: no answer expected, the editor needs none
        heap_caps_free(body);
        httpd_resp_set_status(req, "202 Accepted");
        httpd_resp_send(req, nullptr, 0);
        return ESP_OK;
    }

    // Free slot + request id.
    mcp::Pending *slot = nullptr;
    xSemaphoreTake(mcp::table_lock, portMAX_DELAY);
    for (auto &candidate : mcp::pending) {
        if (!candidate.used) {
            candidate = mcp::Pending{};
            candidate.used = true;
            candidate.id = ++mcp::next_id == 0 ? ++mcp::next_id : mcp::next_id;
            slot = &candidate;
            break;
        }
    }
    xSemaphoreGive(mcp::table_lock);
    if (slot == nullptr) {
        heap_caps_free(body);
        const esp_err_t result = mcp::send_error(req, id_json, -32001, "Too many requests at once, try again");
        cJSON_free(id_json);
        return result;
    }
    slot->idJson = id_json;
    slot->done = xSemaphoreCreateBinary();

    const bool forwarded = mcp::forward_to_executor(server, slot->id, body, len);
    heap_caps_free(body);
    if (!forwarded) {
        const esp_err_t result = mcp::send_error(req, id_json, -32000,
            "Editor not open. Open the Espressynth web editor in a browser (the address of this device), then try again.");
        mcp::release_slot(*slot);
        return result;
    }

    httpd_req_t *async_req = nullptr;
    if (httpd_req_async_handler_begin(req, &async_req) != ESP_OK) {
        mcp::release_slot(*slot);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "async handling unavailable");
        return ESP_FAIL;
    }
    slot->request = async_req;
    if (xTaskCreate(&mcp::wait_task, "mcp_wait", 6144, slot, 5, nullptr) != pdPASS) {
        mcp::send_error(async_req, id_json, -32002, "Out of memory");
        httpd_req_async_handler_complete(async_req);
        mcp::release_slot(*slot);
    }
    return ESP_OK;
}

// GET /mcp would open a server-sent-events stream; this proxy does not offer one.
esp_err_t mcp_get_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_set_hdr(req, "Allow", "POST");
    httpd_resp_send(req, nullptr, 0);
    return ESP_OK;
}

// POST /api/mcp/reply?id=N&s=<session>: the editor's answer to an "mcpRequest".
esp_err_t mcp_reply_handler(httpd_req_t *req) {
    char id_text[16] = {};
    char session_text[40] = {};
    if (!extract_query_param(req, "id", id_text, sizeof(id_text)) ||
        !extract_query_param(req, "s", session_text, sizeof(session_text)) ||
        strlen(mcp::session) != 32 || strcmp(session_text, mcp::session) != 0) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "not the registered editor");
        return ESP_FAIL;
    }
    const uint32_t id = static_cast<uint32_t>(strtoul(id_text, nullptr, 10));
    size_t len = 0;
    char *body = mcp::read_body(req, mcp::kMaxReplyBytes, len);
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid reply size");
        return ESP_FAIL;
    }
    mcp::init_lock();
    bool delivered = false;
    xSemaphoreTake(mcp::table_lock, portMAX_DELAY);
    for (auto &slot : mcp::pending) {
        if (slot.used && slot.id == id && slot.id != 0 && slot.reply == nullptr) {
            slot.reply = body;
            slot.replyLen = len;
            xSemaphoreGive(slot.done);
            delivered = true;
            break;
        }
    }
    xSemaphoreGive(mcp::table_lock);
    if (!delivered) {
        heap_caps_free(body);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no request waits for this answer");
        return ESP_FAIL;
    }
    mcp::keep_executor_alive(req->handle);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// POST /api/preset/delete?name=<name>: removes a named preset from the device - its file, a write
// still parked in the preset cache and its journal sidecar. When it is the active preset the
// device falls back to the unnamed slot (like "New"), which also tells every browser and the
// touch display (they follow the preset change and refresh their preset lists).
esp_err_t preset_delete_handler(httpd_req_t *req) {
    char raw_name[presetpaths::kMaxNameLen] = {};
    if (!extract_preset_name_param(req, raw_name, sizeof(raw_name)) || raw_name[0] == '\0' ||
        !presetpaths::isSafeName(raw_name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset name");
        return ESP_FAIL;
    }

    bool wasActive = false;
    const auto result = presetactions::remove(raw_name, false, &wasActive);
    if (result == presetactions::Result::NotFound) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "preset not found");
        return ESP_FAIL;
    }
    if (result != presetactions::Result::Ok) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not delete preset");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, wasActive ? "{\"deleted\":true,\"wasActive\":true}" : "{\"deleted\":true,\"wasActive\":false}");
    return ESP_OK;
}

// POST /api/preset/rename?name=<old>&to=<new>: renames a named preset on the device (file and
// journal sidecar). The loaded preset is reloaded under its new name, which every browser and the
// touch display follow like any preset change.
esp_err_t preset_rename_handler(httpd_req_t *req) {
    char old_name[presetpaths::kMaxNameLen] = {};
    char new_name[presetpaths::kMaxNameLen] = {};
    if (!extract_query_param(req, "name", old_name, sizeof(old_name)) ||
        !extract_query_param(req, "to", new_name, sizeof(new_name)) ||
        old_name[0] == 0 || new_name[0] == 0 || !presetpaths::isSafeName(old_name) ||
        !presetpaths::isSafeName(new_name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset name");
        return ESP_FAIL;
    }
    if (strcmp(old_name, new_name) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "same name");
        return ESP_FAIL;
    }

    bool wasActive = false;
    switch (presetactions::rename(old_name, new_name, &wasActive)) {
    case presetactions::Result::Ok: break;
    case presetactions::Result::InvalidName:
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset name");
        return ESP_FAIL;
    case presetactions::Result::NotFound:
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "preset not found");
        return ESP_FAIL;
    case presetactions::Result::NameTaken:
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "a preset with that name already exists");
        return ESP_OK;
    default:
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not rename preset");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, wasActive ? "{\"renamed\":true,\"wasActive\":true}" : "{\"renamed\":true,\"wasActive\":false}");
    return ESP_OK;
}

esp_err_t preset_post_handler(httpd_req_t *req) {
    if (req->content_len == 0 || req->content_len > kMaxPresetBodyLen) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset size");
        return ESP_FAIL;
    }

    char raw_name[presetpaths::kMaxNameLen] = {};
    const bool has_name_param = extract_preset_name_param(req, raw_name, sizeof(raw_name));
    if (has_name_param && !presetpaths::isSafeName(raw_name)) {
        // Unlike GET, a save with an invalid name is rejected outright rather than silently
        // falling back to the unnamed slot.
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset name");
        return ESP_FAIL;
    }

    // The whole body lands in PSRAM and is parked there (PresetWriteCache.hpp): the flash
    // write happens later in an output pause, so a save while playing no longer stalls the
    // render task. The reload below reads the parked copy, so the engine is current at once.
    auto *body = static_cast<char *>(heap_caps_malloc(req->content_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    // During a safe start an unnamed save goes to the scratch slot: the user's unnamed preset
    // was not loaded and must not be overwritten by whatever the editor shows instead.
    const bool to_scratch = !has_name_param && safestart::active();
    char target_path[kMaxPathLen];
    if (has_name_param) {
        presetpaths::pathForName(raw_name, target_path, sizeof(target_path));
    } else {
        snprintf(target_path, sizeof(target_path), "%s",
                 to_scratch ? safestart::scratchPath() : presetpaths::unnamedPath());
    }

    // Ignore mkdir failure: directory is created by Feature::Synth::init() on first boot, this
    // is only a defensive fallback if a save races ahead of that.
    mkdir(presetpaths::kDir, 0775);

    size_t received = 0;
    while (received < req->content_len) {
        const int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            heap_caps_free(body);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) httpd_resp_send_408(req);
            else httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not receive preset");
            return ESP_FAIL;
        }
        received += static_cast<size_t>(ret);
    }
    struct stat existing = {};
    const bool is_new_file = stat(target_path, &existing) != 0;
    if (!presetcache::stage(target_path, body, received)) {
        heap_caps_free(body);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not stage preset");
        return ESP_FAIL;
    }
    // A brand-new preset must exist on flash right away (preset list, select's stat check).
    if (is_new_file) {
        presetcache::flushAll();
        presetnames::namesChanged(target_path);
    } else {
        presetnames::contentChanged(target_path);
    }

    // The browser's full state replaces whatever the device journaled for this preset.
    paramjournal::clear(target_path);

    // "layout=1": a page layout of the touch display changed (lcd-layout-editor.js).
    char layout_param[4] = {};
    extract_query_param(req, "layout", layout_param, sizeof(layout_param));
    if (strcmp(layout_param, "1") == 0) ui_layout_changed();

    // "reload=0" (the web UI's Autosave autosave): only parameter values changed, and the
    // running graph already has them - keep it playing. A rebuild drops every held note.
    char reload_param[4] = {};
    extract_query_param(req, "reload", reload_param, sizeof(reload_param));
    const bool queued = strcmp(reload_param, "0") == 0
                            ? true
                            : (has_name_param ? Feature::Synth::request_preset_name(raw_name)
                               : to_scratch   ? Feature::Synth::request_scratch_preset()
                                              : Feature::Synth::request_current_preset());
    if (!queued) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "preset reload unavailable");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"saved\":true}");
    return ESP_OK;
}

// GET /api/preset/live: Knob/Button values the device journaled for the current preset while
// no browser was saving (ParamJournal.hpp), as an array of "paramUpdate"-shaped objects. The
// browser applies them after loading the preset.
esp_err_t preset_live_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    size_t len = 0;
    char *json = paramjournal::toJson(len);
    if (json == nullptr) {
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }
    const esp_err_t ret = httpd_resp_send(req, json, static_cast<ssize_t>(len));
    heap_caps_free(json);
    return ret;
}

// POST /api/wavetable?widget=<Wavetable widget id>, body {"wavetables":[...]} (same
// base64 int16 format as the preset, see Wavetable.h). Live audition for the
// web wavetable editor: the bank is swapped into the running graph (see
// SynthEngine::postLiveWavetable), nothing is written to flash - the preset
// save on "Apply" makes it permanent, "Cancel" posts the original bank back.
esp_err_t wavetable_live_handler(httpd_req_t *req) {
    // 16 tables x ~350 chars base64 + JSON overhead - generous headroom.
    constexpr size_t kMaxWavetableBodyLen = 16 * 1024;
    if (req->content_len == 0 || req->content_len > kMaxWavetableBodyLen) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid wavetable size");
        return ESP_FAIL;
    }
    char widget_id[24] = {};
    if (!extract_query_param(req, "widget", widget_id, sizeof(widget_id)) || widget_id[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing widget");
        return ESP_FAIL;
    }

    auto *body = static_cast<char *>(heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    size_t received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            heap_caps_free(body);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) httpd_resp_send_408(req);
            return ESP_FAIL;
        }
        received += static_cast<size_t>(ret);
    }
    body[received] = '\0';

    cJSON *root = cJSON_ParseWithLength(body, received);
    heap_caps_free(body);
    wavetable::Bank *bank =
        root != nullptr ? wavetable::parse(cJSON_GetObjectItemCaseSensitive(root, "wavetables"), false) : nullptr;
    cJSON_Delete(root);
    if (bank == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid wavetables");
        return ESP_FAIL;
    }
    // postLiveWavetable() owns the bank reference from here on, even on failure.
    if (!engine().postLiveWavetable(widget_id, bank)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "wavetable queue full");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"applied\":true}");
    return ESP_OK;
}

namespace {
// Escapes '"' and '\' so a preset/marker name is safe to embed inside a JSON string literal.
// presetpaths::isSafeName() already excludes control characters and path separators but not
// quotes, so this stays defensive.
void json_escape_to_buf(const char *s, char *out, size_t out_size) {
    size_t o = 0;
    for (const char *p = s; *p != '\0' && o + 2 < out_size; ++p) {
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
        }
        out[o++] = *p;
    }
    out[o] = '\0';
}
} // namespace

esp_err_t presets_list_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    const presetnames::List names;
    httpd_resp_sendstr_chunk(req, "{\"presets\":[");
    for (size_t i = 0; i < names.count(); ++i) {
        char name[2 * presetpaths::kMaxNameLen], item[sizeof(name) + 4];
        json_escape_to_buf(names[i], name, sizeof(name));
        snprintf(item, sizeof(item), "%s\"%s\"", i == 0 ? "" : ",", name);
        httpd_resp_sendstr_chunk(req, item);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, nullptr);
}

// ---- /api/backup (full system backup: named presets + current + last-active marker) ----

esp_err_t backup_export_handler(httpd_req_t *req) {
    presetcache::flushAll(); // the export reads files - deferred saves must be on flash first
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"espressynth-backup.json\"");

    char last_active[presetpaths::kMaxNameLen] = {};
    presetpaths::readLastMarker(last_active, sizeof(last_active));
    char last_active_escaped[presetpaths::kMaxNameLen * 2] = {};
    json_escape_to_buf(last_active, last_active_escaped, sizeof(last_active_escaped));

    char header[presetpaths::kMaxNameLen * 2 + 64];
    snprintf(header, sizeof(header), "{\"version\":1,\"lastActive\":\"%s\",\"presets\":{", last_active_escaped);
    if (httpd_resp_send_chunk(req, header, strlen(header)) != ESP_OK) {
        return ESP_FAIL;
    }

    DIR *dir = opendir(presetpaths::kDir);
    if (dir == nullptr) {
        httpd_resp_send_chunk(req, "}}", 2);
        httpd_resp_send_chunk(req, nullptr, 0);
        return ESP_OK;
    }

    auto *buffer = static_cast<char *>(heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (buffer == nullptr) {
        closedir(dir);
        httpd_resp_send_chunk(req, nullptr, 0);
        return ESP_FAIL;
    }

    bool first = true;
    bool write_error = false;
    struct dirent *entry;
    while (!write_error && (entry = readdir(dir)) != nullptr) {
        const char *fname = entry->d_name;
        if (fname[0] == '.') continue;
        const size_t len = strlen(fname);
        if (len < 6 || strcmp(fname + len - 5, ".json") != 0) continue;

        char entry_path[kMaxPathLen];
        snprintf(entry_path, sizeof(entry_path), "%s/%s", presetpaths::kDir, fname);
        FILE *file = fopen(entry_path, "rb");
        if (file == nullptr) continue;

        char name_escaped[presetpaths::kMaxNameLen * 2] = {};
        json_escape_to_buf(fname, name_escaped, sizeof(name_escaped));

        char key_prefix[presetpaths::kMaxNameLen * 2 + 8];
        snprintf(key_prefix, sizeof(key_prefix), "%s\"%s\":", first ? "" : ",", name_escaped);
        if (httpd_resp_send_chunk(req, key_prefix, strlen(key_prefix)) != ESP_OK) {
            write_error = true;
            fclose(file);
            break;
        }
        first = false;

        size_t bytes_read;
        while ((bytes_read = fread(buffer, 1, 4096, file)) > 0) {
            if (httpd_resp_send_chunk(req, buffer, bytes_read) != ESP_OK) {
                write_error = true;
                break;
            }
        }
        fclose(file);
    }
    closedir(dir);
    heap_caps_free(buffer);

    if (write_error) {
        httpd_resp_send_chunk(req, nullptr, 0);
        return ESP_FAIL;
    }

    cJSON *numbers = programs::toJson();
    char *numbers_text = cJSON_PrintUnformatted(numbers);
    cJSON_Delete(numbers);
    httpd_resp_sendstr_chunk(req, "},\"programs\":");
    httpd_resp_sendstr_chunk(req, numbers_text != nullptr ? numbers_text : "{}");
    cJSON_free(numbers_text);
    httpd_resp_send_chunk(req, "}", 1);
    httpd_resp_send_chunk(req, nullptr, 0);
    return ESP_OK;
}

constexpr size_t kMaxBackupBodyLen = 4 * 1024 * 1024;

esp_err_t backup_restore_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");

    if (req->content_len == 0 || req->content_len > kMaxBackupBodyLen) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid backup size");
        return ESP_FAIL;
    }

    auto *body = static_cast<char *>(heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body == nullptr) {
        body = static_cast<char *>(heap_caps_malloc(req->content_len + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    size_t received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            heap_caps_free(body);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) httpd_resp_send_408(req);
            return ESP_FAIL;
        }
        received += static_cast<size_t>(ret);
    }
    body[received] = '\0';

    cJSON *root = cJSON_ParseWithLength(body, received);
    heap_caps_free(body);
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }

    cJSON *presets = cJSON_GetObjectItemCaseSensitive(root, "presets");
    if (!cJSON_IsObject(presets)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing presets object");
        return ESP_FAIL;
    }

    // Ignore mkdir failure: directory is created by Feature::Synth::init() on first boot, this
    // is only a defensive fallback (see preset_post_handler's identical call).
    mkdir(presetpaths::kDir, 0775);

    int restored_count = 0;
    cJSON *entry = nullptr;
    cJSON_ArrayForEach(entry, presets) {
        const char *fname = entry->string;
        if (fname == nullptr) continue;

        char target_path[kMaxPathLen];
        const size_t flen = strlen(fname);
        if (strcmp(fname, "current.json") == 0) {
            snprintf(target_path, sizeof(target_path), "%s", presetpaths::unnamedPath());
        } else if (flen > 5 && strcmp(fname + flen - 5, ".json") == 0) {
            char name_only[presetpaths::kMaxNameLen];
            size_t name_len = flen - 5;
            if (name_len >= sizeof(name_only)) name_len = sizeof(name_only) - 1;
            memcpy(name_only, fname, name_len);
            name_only[name_len] = '\0';
            if (!presetpaths::isSafeName(name_only)) continue;
            presetpaths::pathForName(name_only, target_path, sizeof(target_path));
        } else {
            continue; // unrecognized key, skip defensively
        }

        char *serialized = cJSON_PrintUnformatted(entry);
        if (serialized == nullptr) continue;

        FILE *file = fopen(target_path, "wb");
        if (file != nullptr) {
            fwrite(serialized, 1, strlen(serialized), file);
            fclose(file);
            ++restored_count;
        }
        cJSON_free(serialized);
    }

    // Program Change numbers; older backups have none and leave them as they are.
    if (const cJSON *numbers = cJSON_GetObjectItemCaseSensitive(root, "programs"); cJSON_IsObject(numbers)) programs::fromJson(numbers);

    cJSON *last_active_json = cJSON_GetObjectItemCaseSensitive(root, "lastActive");
    if (cJSON_IsString(last_active_json) && last_active_json->valuestring[0] != '\0' &&
        presetpaths::isSafeName(last_active_json->valuestring)) {
        presetpaths::writeLastMarker(last_active_json->valuestring);
    }

    cJSON_Delete(root);

    // Reload whatever is now the active preset so the running engine reflects the restore.
    char active_path[kMaxPathLen];
    char active_name[presetpaths::kMaxNameLen] = {};
    presetpaths::resolveActivePath(active_path, sizeof(active_path), active_name, sizeof(active_name));
    if (active_name[0] != '\0') {
        Feature::Synth::request_preset_name(active_name);
    } else {
        Feature::Synth::request_current_preset();
    }

    char response[64];
    presetnames::everythingChanged();
    snprintf(response, sizeof(response), "{\"restored\":true,\"count\":%d}", restored_count);
    httpd_resp_sendstr(req, response);
    return ESP_OK;
}

// ---- /api/samples, /api/soundfonts ----

esp_err_t samples_list_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");

    DIR *dir = opendir(samplepaths::kDir);
    if (dir == nullptr) {
        httpd_resp_sendstr(req, "{\"samples\":[]}");
        return ESP_OK;
    }

    char json[1024];
    int offset = snprintf(json, sizeof(json), "{\"samples\":[");
    bool first = true;
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr && offset > 0 && static_cast<size_t>(offset) < sizeof(json)) {
        const char *fname = entry->d_name;
        if (fname[0] == '.') continue;
        const size_t len = strlen(fname);
        if (len < 5 || strcmp(fname + len - 4, ".wav") != 0) continue;
        offset += snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "%s\"%s\"",
                            first ? "" : ",", fname);
        first = false;
    }
    closedir(dir);

    if (offset > 0 && static_cast<size_t>(offset) < sizeof(json)) {
        snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "]}");
        httpd_resp_sendstr(req, json);
    } else {
        httpd_resp_sendstr(req, "{\"samples\":[]}");
    }
    return ESP_OK;
}

bool has_sf2_extension(const char *name) {
    const size_t len = name != nullptr ? strlen(name) : 0;
    if (len < 4) return false;
    const char *ext = name + len - 4;
    return ext[0] == '.' && (ext[1] == 's' || ext[1] == 'S') && (ext[2] == 'f' || ext[2] == 'F') && ext[3] == '2';
}

void append_soundfonts(const char *root, const char *volume, char *json, size_t size, int &offset, bool &first) {
    char dir_path[256];
    snprintf(dir_path, sizeof(dir_path), "%s/soundfonts", root);
    DIR *dir = opendir(dir_path);
    if (dir == nullptr) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr && offset > 0 && static_cast<size_t>(offset) < size) {
        if (entry->d_name[0] == '.' || !has_sf2_extension(entry->d_name)) continue;
        // Headroom for GCC's -Wformat-truncation: dir_path (256) and entry->d_name (dirent's
        // own array, up to 255) both worst-cased by the compiler.
        char full_path[256 + 1 + 255];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);
        struct stat st = {};
        if (stat(full_path, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        offset += snprintf(json + offset, size - static_cast<size_t>(offset),
                            "%s{\"volume\":\"%s\",\"path\":\"soundfonts/%s\",\"name\":\"%s\",\"size\":%llu}",
                            first ? "" : ",", volume, entry->d_name, entry->d_name,
                            static_cast<unsigned long long>(st.st_size));
        first = false;
    }
    closedir(dir);
}

esp_err_t soundfonts_list_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[4096];
    // SoundFonts are SD-only; sdMounted lets the UI say why the list is empty.
    if (!Feature::SDCard::is_mounted()) {
        httpd_resp_sendstr(req, "{\"soundfonts\":[],\"sdMounted\":false}");
        return ESP_OK;
    }
    int offset = snprintf(json, sizeof(json), "{\"sdMounted\":true,\"soundfonts\":[");
    bool first = true;
    append_soundfonts(Feature::SDCard::MOUNT_POINT, "sd", json, sizeof(json), offset, first);
    if (offset <= 0 || static_cast<size_t>(offset) >= sizeof(json) - 2) {
        httpd_resp_sendstr(req, "{\"soundfonts\":[],\"sdMounted\":true}");
        return ESP_OK;
    }
    snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "]}");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ---- /api/midi/devices ----

// The frontend (main.js's renderMidiDevices()) expects "devices" as a flat array of display-
// name strings - NOT objects - and treats any name starting with "BLE-MIDI " as a BLE chip
// (right-click to disconnect). USB Device MIDI (this board acting as a class-compliant MIDI
// device a PC/host would see) is deliberately not listed here - it is the reverse relationship
// of "an external keyboard connected to this board", which is what this list is for.
esp_err_t midi_devices_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[256];
    int offset = snprintf(json, sizeof(json), "{\"devices\":[");
    bool first = true;
#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
    if (Feature::MIDI::is_connected()) {
        offset += snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "%s\"USB MIDI (device %u)\"",
                            first ? "" : ",", static_cast<unsigned>(Feature::MIDI::connected_device_address()));
        first = false;
    }
#endif
#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
    const uint8_t ble_count = Feature::BLE::MIDI::connected_count();
    for (uint8_t i = 0; i < ble_count && offset > 0 && static_cast<size_t>(offset) < sizeof(json); ++i) {
        offset += snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "%s\"BLE-MIDI %u\"",
                            first ? "" : ",", static_cast<unsigned>(i + 1));
        first = false;
    }
#endif
    if (offset > 0 && static_cast<size_t>(offset) < sizeof(json)) {
        snprintf(json + offset, sizeof(json) - static_cast<size_t>(offset), "]}");
        httpd_resp_sendstr(req, json);
    } else {
        httpd_resp_sendstr(req, "{\"devices\":[]}");
    }
    return ESP_OK;
}

#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
// ---- /api/ble ----

// GET: BLE state for the Settings > Bluetooth dialog (main.js renderBleSettings()). Only
// registered when BLE is compiled in, so the frontend hides the section on a 404.
esp_err_t ble_get_handler(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ready", Feature::BLE::is_ready());
    cJSON_AddBoolToObject(root, "scanning", Feature::BLE::is_scanning());
    char mac[18];

    cJSON *known = cJSON_AddArrayToObject(root, "known");
    const int known_count = Feature::BLE::known_device_count();
    for (int i = 0; i < known_count; ++i) {
        const Feature::BLE::KnownDevice device = Feature::BLE::known_device_at(i);
        Feature::BLE::format_mac(device.addr, mac, sizeof(mac));
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "mac", mac);
        cJSON_AddStringToObject(item, "name", device.name);
        cJSON_AddBoolToObject(item, "auto", device.autoconnect);
        cJSON_AddBoolToObject(item, "connected", Feature::BLE::is_connected_mac(device.addr));
        cJSON_AddItemToArray(known, item);
    }

    cJSON *connected = cJSON_AddArrayToObject(root, "connected");
    const int connected_count = Feature::BLE::connected_device_count();
    for (int i = 0; i < connected_count; ++i) {
        const Feature::BLE::ConnectedDevice device = Feature::BLE::connected_device_at(i);
        Feature::BLE::format_mac(device.addr, mac, sizeof(mac));
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "mac", mac);
        cJSON_AddStringToObject(item, "name", device.name);
        cJSON_AddStringToObject(item, "cls", device.device_class);
        cJSON_AddItemToArray(connected, item);
    }

    cJSON *found = cJSON_AddArrayToObject(root, "found");
    const int found_count = Feature::BLE::discovered_device_count();
    for (int i = 0; i < found_count; ++i) {
        const Feature::BLE::DiscoveredDevice device = Feature::BLE::discovered_device_at(i);
        Feature::BLE::format_mac(device.addr, mac, sizeof(mac));
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "mac", mac);
        cJSON_AddStringToObject(item, "name", device.name);
        cJSON_AddStringToObject(item, "cls", device.device_class);
        cJSON_AddNumberToObject(item, "rssi", device.rssi);
        cJSON_AddItemToArray(found, item);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return ESP_OK;
}

// POST /api/ble?action=scan | connect|disconnect|forget&mac=AA:.. | auto&mac=AA:..&on=0|1
// Non-blocking: a scan only starts here; the browser polls GET until "scanning" is false.
esp_err_t ble_post_handler(httpd_req_t *req) {
    char action[16] = {};
    char mac[24] = {};
    char on[4] = {};
    extract_query_param(req, "action", action, sizeof(action));
    extract_query_param(req, "mac", mac, sizeof(mac));
    extract_query_param(req, "on", on, sizeof(on));

    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (!Feature::BLE::is_ready()) err = ESP_ERR_INVALID_STATE;
    else if (strcmp(action, "scan") == 0) err = Feature::BLE::start_scan(5000);
    else if (strcmp(action, "connect") == 0) err = Feature::BLE::connect_by_mac(mac);
    else if (strcmp(action, "disconnect") == 0) err = Feature::BLE::disconnect_by_mac(mac);
    else if (strcmp(action, "forget") == 0) err = Feature::BLE::forget(mac);
    else if (strcmp(action, "auto") == 0) err = Feature::BLE::set_autoconnect(mac, strcmp(on, "1") == 0);

    httpd_resp_set_type(req, "application/json");
    if (err != ESP_OK) {
        char json[96];
        snprintf(json, sizeof(json), "{\"error\":\"%s\"}",
                 err == ESP_ERR_NOT_FOUND ? "unknown device" : esp_err_to_name(err));
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, json);
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}
#endif

// ---- /api/masterclock ----

// One-shot hydration for a freshly-opened tab (initial page load, or any
// reconnect): plain synchronous GET, so - unlike trying to push a WS frame
// during the /ws upgrade handshake itself (tried first; the frame never
// actually reached the client, confirmed live) - there is no handshake-
// timing race to get wrong. Live updates while already connected still go
// out over the "masterClock" WS broadcast in broadcast_clock_tick().
esp_err_t masterclock_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[256];
    const int n = synth::formatMasterClockJson(json, sizeof(json));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(json)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ---- /api/settings/device ----

// One-shot hydration for the Settings dialog (device name + the two preset-
// nav Learn bindings, DeviceSettings.h) - same "plain GET, no WS handshake
// race" reasoning as masterclock_handler above. Saved via the "@deviceSettings"
// paramUpdate branch in the /ws handler below, not a POST here.
esp_err_t device_settings_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[760], address[80] = "";
#if defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_ETHERNET)
    Feature::Net::address(address, sizeof(address));
#endif
    int n = synth::formatDeviceSettingsJson(json, sizeof(json));
    if (n <= 1 || static_cast<size_t>(n) >= sizeof(json)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    // WS2812 string (features/io/led_strip_manager.hpp) rides along here instead of its own
    // route - the URI handler table is nearly full. ledActiveCount is what the running driver
    // addresses (settings only apply after a reboot), which is what RGB LED widgets validate against.
    const auto &led = Feature::LedStrip::settings();
    snprintf(json + n - 1, sizeof(json) - static_cast<size_t>(n - 1),
             ",\"ledEnabled\":%s,\"ledPin\":%d,\"ledCount\":%u,\"ledActiveCount\":%u,\"ledMaxCount\":%u,\"address\":\"%s\"}",
             "true", led.pin,
             static_cast<unsigned>(led.count), static_cast<unsigned>(Feature::LedStrip::active_count()),
             static_cast<unsigned>(Feature::LedStrip::kMaxLeds), address);
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

#if defined(CONFIG_APP_ENABLE_WIFI)
// ---- /api/settings/network, /api/wifi/scan (Wi-Fi station; the password is write-only) ----

// Fields shared by the settings and scan responses. The UI reads both the "wifi*" names (settings)
// and the plain ones (scan).
void add_wifi_status(cJSON *root) {
    const bool connected = Feature::WiFi::is_connected();
    char ip[16] = "";
    esp_netif_ip_info_t info{};
    if (connected && Feature::WiFi::get_ip_info(info) == ESP_OK) {
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    }
    cJSON_AddBoolToObject(root, "wifiAvailable", true);
    cJSON_AddBoolToObject(root, "available", true);
    cJSON_AddBoolToObject(root, "wifiEnabled", true); // always on; the Kconfig option APP_ENABLE_WIFI decides
    cJSON_AddBoolToObject(root, "enabled", true);
    cJSON_AddBoolToObject(root, "wifiConnected", connected);
    cJSON_AddBoolToObject(root, "connected", connected);
    cJSON_AddStringToObject(root, "wifiIp", ip);
#if defined(CONFIG_APP_ENABLE_WIFI_CAPTIVE_PORTAL)
    cJSON_AddBoolToObject(root, "wifiPortal", Feature::WiFi::is_captive_portal_active());
    cJSON_AddStringToObject(root, "wifiPortalSsid", CONFIG_WIFI_CAPTIVE_PORTAL_SSID);
#endif
}

esp_err_t send_json_object(httpd_req_t *req, cJSON *root) {
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return ESP_OK;
}

esp_err_t network_settings_get_handler(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    // Ethernet is DHCP-only and the Wi-Fi station has no static-IP support, so the UI hides
    // those controls (ethAvailable / wifiStaticIp).
    cJSON_AddBoolToObject(root, "ethAvailable", false);
    cJSON_AddBoolToObject(root, "wifiStaticIp", false);
    cJSON_AddStringToObject(root, "wifiSsid", Feature::WiFi::configured_ssid());
    add_wifi_status(root);
    return send_json_object(req, root);
}

esp_err_t network_settings_post_handler(httpd_req_t *req) {
    constexpr size_t kMaxBodyLen = 1024;
    if (req->content_len == 0 || req->content_len > kMaxBodyLen) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid size");
        return ESP_FAIL;
    }
    char body[kMaxBodyLen + 1];
    size_t received = 0;
    while (received < req->content_len) {
        const int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) httpd_resp_send_408(req);
            return ESP_FAIL;
        }
        received += static_cast<size_t>(ret);
    }
    body[received] = '\0';

    cJSON *root = cJSON_ParseWithLength(body, received);
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }
    const cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(root, "wifiSsid");
    const cJSON *password_item = cJSON_GetObjectItemCaseSensitive(root, "wifiPassword");

    const char *ssid = cJSON_IsString(ssid_item) ? ssid_item->valuestring : Feature::WiFi::configured_ssid();
    const char *password = cJSON_IsString(password_item) ? password_item->valuestring : "";

    const char *error = nullptr;
    if (strlen(ssid) > 32) {
        error = "SSID too long (max 32)";
    } else if (strlen(password) > 64 || (password[0] != '\0' && strlen(password) < 8)) {
        error = "Password needs 8 to 64 characters";
    }
    if (error != nullptr) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        char json[96];
        snprintf(json, sizeof(json), "{\"error\":\"%s\"}", error);
        httpd_resp_sendstr(req, json);
        return ESP_OK;
    }

    // The UI never gets the saved password back, so a blank field means "keep it" as long as
    // the SSID is unchanged; a new SSID with a blank password is an open network.
    char keep_password[65] = {};
    if (password[0] == '\0' && strcmp(ssid, Feature::WiFi::configured_ssid()) == 0) {
        snprintf(keep_password, sizeof(keep_password), "%s", Feature::WiFi::configured_password());
        password = keep_password;
    }
    const esp_err_t err = Feature::WiFi::apply_settings(ssid, password);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, err == ESP_OK ? "{\"applied\":true}" : "{\"applied\":false}");
    return ESP_OK;
}

esp_err_t wifi_scan_start_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    if (!Feature::WiFi::scan_start()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"error\":\"scan already running\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"started\":true}");
    return ESP_OK;
}

esp_err_t wifi_scan_result_handler(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    cJSON *networks = root != nullptr ? cJSON_AddArrayToObject(root, "networks") : nullptr;
    if (root == nullptr || networks == nullptr) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    const Feature::WiFi::ScanState state = Feature::WiFi::scan_state();
    cJSON_AddBoolToObject(root, "scanning", state == Feature::WiFi::ScanState::Running);
    if (state == Feature::WiFi::ScanState::Failed) cJSON_AddStringToObject(root, "error", "scan failed");
    if (state == Feature::WiFi::ScanState::Done) {
        for (int i = 0; i < Feature::WiFi::async_scan_count; ++i) {
            const auto &ap = Feature::WiFi::async_scan_results[i];
            cJSON *entry = cJSON_CreateObject();
            if (entry == nullptr) break;
            cJSON_AddStringToObject(entry, "ssid", ap.ssid);
            cJSON_AddNumberToObject(entry, "rssi", ap.rssi);
            cJSON_AddBoolToObject(entry, "auth", ap.authmode != WIFI_AUTH_OPEN);
            cJSON_AddItemToArray(networks, entry);
        }
    }
    add_wifi_status(root);
    return send_json_object(req, root);
}
#endif // CONFIG_APP_ENABLE_WIFI

// ---- /api/version, /api/diagnostics/memory ----

#if defined(CONFIG_CROWPANEL_BATTERY_STATUS)
// ---- /api/battery (header battery indicator) ----
esp_err_t battery_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    Board::BatteryStatus status{};
    if (Board::read_battery(status) != ESP_OK) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"error\":\"battery status unavailable\"}");
        return ESP_OK;
    }
    static const char *const kStates[] = {"idle", "charging", "full", "discharging", "error"};
    const char *state = status.state < sizeof(kStates) / sizeof(kStates[0]) ? kStates[status.state] : "unknown";
    char json[96];
    snprintf(json, sizeof(json), "{\"millivolts\":%lu,\"percent\":%u,\"state\":\"%s\"}",
             static_cast<unsigned long>(status.millivolts), static_cast<unsigned>(status.percent), state);
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}
#endif

esp_err_t version_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    const esp_app_desc_t *desc = esp_app_get_description();
    // Safe start (SafeStart.h): the editor tells the user why the device came up without a preset.
    char safe_start[220] = "null";
    if (safestart::active()) {
        char skipped_escaped[presetpaths::kMaxNameLen * 2] = {};
        json_escape_to_buf(safestart::skippedName(), skipped_escaped, sizeof(skipped_escaped));
        snprintf(safe_start, sizeof(safe_start), "{\"reason\":\"%s\",\"skipped\":\"%s\"}", safestart::reason(),
                 skipped_escaped);
    }
    // Add-on hardware that this boot runs with (hardware_settings.hpp); the editor hides the widgets
    // of everything else. The gpio flags are always true, kept for older editors.
    const auto &hw = Feature::Hardware::active();
    const auto flag = [](bool on) { return on ? "true" : "false"; };
    // Touch display: the page layout editor works in its pixels and offers its fonts.
    char display_json[160] = "null";
    UiDisplayInfo display{};
    if (ui_display_info(&display)) {
        int used = snprintf(display_json, sizeof(display_json), "{\"w\":%u,\"h\":%u,\"contentW\":%u,\"contentH\":%u,\"fonts\":[",
                            display.width, display.height, display.content_width, display.content_height);
        for (uint8_t i = 0; i < display.font_count; ++i)
            used += snprintf(display_json + used, sizeof(display_json) - used, "%s%u", i ? "," : "", display.fonts[i]);
        snprintf(display_json + used, sizeof(display_json) - used, "]}");
    }
    char json[880];
    snprintf(json, sizeof(json),
             "{\"version\":\"%s\",\"es8311\":%s,\"speaker\":%s,\"pdmMic\":%s,\"battery\":%s,\"externalOut\":%s,\"externalIn\":%s,\"ads1115\":%s,\"gp8413\":%s,\"gpioInput\":%s,"
             "\"gpioOutputs\":%s,\"gitVersion\":\"%s\",\"safeStart\":%s,\"display\":%s}",
             FIRMWARE_VERSION,
#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
             "true",
#else
             "false",
#endif
             flag(Feature::Hardware::kBuiltInSpeaker), flag(hw.pdm_mic.enabled),
#if defined(CONFIG_CROWPANEL_BATTERY_STATUS)
             "true",
#else
             "false",
#endif
             flag(hw.audio_chip.type != Feature::Hardware::AudioChip::None), flag(hw.audio_chip.din >= 0), flag(hw.ads1115),
             flag(hw.gp8413), flag(true), flag(true),
             desc->version, safe_start, display_json);
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

esp_err_t i2c_devices_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[1536];
    int len = snprintf(json, sizeof(json), "{\"devices\":[");
    const size_t count = Feature::IO::I2CDeviceRegistry::count();
    for (size_t i = 0; i < count && len > 0 && static_cast<size_t>(len) < sizeof(json); ++i) {
        Feature::IO::DetectedI2CDevice dev;
        if (!Feature::IO::I2CDeviceRegistry::get(i, dev)) continue;
        len += snprintf(json + len, sizeof(json) - static_cast<size_t>(len),
                         "%s{\"name\":\"%s\",\"bus\":%u,\"address\":\"0x%02X\"}", i == 0 ? "" : ",", dev.name,
                         dev.bus_port, dev.address);
    }
    if (len < 0 || static_cast<size_t>(len) >= sizeof(json) - 2) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    snprintf(json + len, sizeof(json) - static_cast<size_t>(len), "]}");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ---- /api/settings/hardware, /api/system/restart ----

// Sends `root` and frees it.
esp_err_t send_json(httpd_req_t *req, cJSON *root) {
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return ESP_OK;
}

// Add-on hardware (features/io/hardware_settings.hpp). Independent of the synth engine, so that a
// board without any audio output can be given one here.
esp_err_t hardware_settings_get_handler(httpd_req_t *req) {
    namespace hw = Feature::Hardware;
    const auto describe = [](bool on, esp_err_t err) {
        if (!on) return "off";
        if (err == ESP_OK) return "running";
        return err == ESP_ERR_NOT_FINISHED ? "starting" : esp_err_to_name(err);
    };
    const auto modules = [](const char *name) {
        int count = 0;
        for (size_t i = 0; i < Feature::IO::I2CDeviceRegistry::count(); ++i) {
            Feature::IO::DetectedI2CDevice device;
            if (Feature::IO::I2CDeviceRegistry::get(i, device) && strcmp(device.name, name) == 0) ++count;
        }
        return count;
    };

    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "saved", hw::to_json(hw::saved()));
    cJSON_AddStringToObject(root, "activeChip", hw::audio_chip_name(hw::active().audio_chip.type));
    cJSON_AddBoolToObject(root, "restartRequired", !hw::same(hw::active(), hw::saved()));
    cJSON_AddBoolToObject(root, "skipped", hw::skipped());
#if defined(CONFIG_APP_ENABLE_I2C0)
    cJSON_AddBoolToObject(root, "i2c0", true);
#else
    cJSON_AddBoolToObject(root, "i2c0", false);
#endif
#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    cJSON_AddBoolToObject(root, "es8311", true);
#else
    cJSON_AddBoolToObject(root, "es8311", false);
#endif
    cJSON *fixed = cJSON_AddObjectToObject(root, "fixed");
    cJSON_AddBoolToObject(fixed, "speaker", hw::kBuiltInSpeaker);
    cJSON_AddBoolToObject(fixed, "pdmMic", hw::kPdmMicFixed);

    const auto &active = hw::active();
    const auto &status = hw::status();
    cJSON *state = cJSON_AddObjectToObject(root, "status");
    cJSON_AddStringToObject(state, "i2c1", describe(active.i2c1.enabled, status.i2c1));
    cJSON_AddStringToObject(state, "speaker", describe(hw::kBuiltInSpeaker, status.speaker));
    cJSON_AddStringToObject(state, "audioChip",
                            describe(active.audio_chip.type != hw::AudioChip::None, status.audio_chip));
    cJSON_AddStringToObject(state, "pdmMic", describe(active.pdm_mic.enabled, status.pdm_mic));
    char text[24];
    const auto add_modules = [&](const char *key, const char *name, bool on) {
        const int count = modules(name);
        if (!on) snprintf(text, sizeof(text), "off");
        else if (count == 0) snprintf(text, sizeof(text), "not found");
        else snprintf(text, sizeof(text), "%d found", count);
        cJSON_AddStringToObject(state, key, text);
    };
    add_modules("ads1115", "ADS1115", active.ads1115);
    add_modules("gp8413", "GP8413", active.gp8413);

    // Every usable GPIO; "owner" when something other than add-on hardware holds it.
    cJSON *pins = cJSON_AddArrayToObject(root, "pins");
    for (int pin = 0; pin < SOC_GPIO_PIN_COUNT; ++pin) {
        if (!GPIO_IS_VALID_GPIO(pin)) continue;
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "pin", pin);
        const char *owner = hw::other_pin_owner(pin, Feature::LedStrip::settings().pin);
        if (owner != nullptr) cJSON_AddStringToObject(entry, "owner", owner);
        cJSON_AddItemToArray(pins, entry);
    }

    return send_json(req, root);
}

// Receives a small JSON object. nullptr after an error response; the caller owns the result.
cJSON *receive_json_object(httpd_req_t *req, size_t max_length = 1024) {
    if (req->content_len == 0 || req->content_len > max_length) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid size");
        return nullptr;
    }
    auto *body = static_cast<char *>(heap_caps_malloc(req->content_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return nullptr;
    }
    size_t received = 0;
    while (received < req->content_len) {
        const int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            heap_caps_free(body);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) httpd_resp_send_408(req);
            return nullptr;
        }
        received += static_cast<size_t>(ret);
    }
    cJSON *root = cJSON_ParseWithLength(body, received);
    heap_caps_free(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return nullptr;
    }
    return root;
}

// Checks and stores the configuration; it takes effect at the next boot.
esp_err_t hardware_settings_post_handler(httpd_req_t *req) {
    namespace hw = Feature::Hardware;
    cJSON *root = receive_json_object(req);
    if (root == nullptr) return ESP_FAIL;
    const hw::Settings settings = hw::from_json(root);
    cJSON_Delete(root);

    char error[128] = {};
    if (hw::validate(settings, Feature::LedStrip::settings().pin, error, sizeof(error))) {
        const esp_err_t err = hw::save(settings);
        if (err != ESP_OK) snprintf(error, sizeof(error), "Saving failed: %s", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "application/json");
    char json[200];
    if (error[0] != '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        snprintf(json, sizeof(json), "{\"error\":\"%s\"}", error);
    } else {
        snprintf(json, sizeof(json), "{\"saved\":true,\"restartRequired\":%s}",
                 hw::same(hw::active(), hw::saved()) ? "false" : "true");
    }
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ---- /api/settings/controls: rotary encoders, buttons and pots (features/panel) ----
esp_err_t panel_settings_get_handler(httpd_req_t *req) {
    namespace hw = Feature::Hardware;
    cJSON *root = Feature::Panel::to_json(Feature::Panel::settings());
    cJSON *readings = cJSON_AddObjectToObject(root, "readings"); // pots, for "Calibrate"
    for (int i = 0; i < panel::kElements; ++i) {
        if (!Feature::Panel::settings().elements[i].pot()) continue;
        char number[4];
        snprintf(number, sizeof(number), "%d", i + 1);
        cJSON_AddNumberToObject(readings, number, static_cast<double>(Feature::Panel::reading(i)));
    }
    cJSON_AddBoolToObject(root, "adsActive", hw::active().ads1115_pots);
    cJSON_AddBoolToObject(root, "adsSaved", hw::saved().ads1115_pots);
    cJSON *buses = cJSON_AddArrayToObject(root, "buses");
    for (int port = 0; port < 2; ++port)
        if (Board::get_i2c_bus_handle(port) != nullptr) cJSON_AddItemToArray(buses, cJSON_CreateNumber(port));
    cJSON *pins = cJSON_AddArrayToObject(root, "pins"); // usable GPIOs; "owner" when something else holds it
    for (int pin = 0; pin < SOC_GPIO_PIN_COUNT; ++pin) {
        if (!GPIO_IS_VALID_GPIO(pin)) continue;
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "pin", pin);
        int unit, channel;
        if (Feature::Panel::analog_pin(pin, unit, channel)) cJSON_AddBoolToObject(entry, "analog", true);
        const char *owner = hw::pin_owner(pin);
        if (owner == nullptr) owner = hw::other_pin_owner(pin, Feature::LedStrip::settings().pin, false);
        if (owner != nullptr) cJSON_AddStringToObject(entry, "owner", owner);
        cJSON_AddItemToArray(pins, entry);
    }
    return send_json(req, root);
}

esp_err_t panel_settings_post_handler(httpd_req_t *req) {
    cJSON *root = receive_json_object(req, 6144);
    if (root == nullptr) return ESP_FAIL;
    Feature::Panel::Settings settings;
    Feature::Panel::from_json(root, settings);
    cJSON_Delete(root);
    char error[128] = {};
    cJSON *reply = cJSON_CreateObject();
    if (Feature::Panel::validate(settings, Feature::LedStrip::settings().pin, error, sizeof(error))) {
        Feature::Panel::apply_settings(settings);
        cJSON_AddBoolToObject(reply, "ok", true);
    } else {
        httpd_resp_set_status(req, "400 Bad Request");
        cJSON_AddStringToObject(reply, "error", error);
    }
    const esp_err_t ret = send_json(req, reply);
    if (error[0] == '\0') broadcast_json("{\"type\":\"panelSettings\"}");
    return ret;
}

#if defined(CONFIG_APP_ENABLE_AUDIO)
// ---- /api/settings/codec: live settings of the add-on audio chip (external_audio.hpp) ----
esp_err_t codec_settings_get_handler(httpd_req_t *req) {
    return send_json(req, Feature::Audio::External::controls_json());
}

esp_err_t codec_settings_post_handler(httpd_req_t *req) {
    cJSON *root = receive_json_object(req);
    if (root == nullptr) return ESP_FAIL;
    char error[96] = {};
    const bool ok = Feature::Audio::External::set_controls(root, error, sizeof(error));
    cJSON_Delete(root);
    cJSON *reply = cJSON_CreateObject();
    if (ok) {
        cJSON_AddBoolToObject(reply, "ok", true);
    } else {
        httpd_resp_set_status(req, "400 Bad Request");
        cJSON_AddStringToObject(reply, "error", error);
    }
    return send_json(req, reply);
}
#endif

#if defined(CONFIG_APP_ENABLE_I2C)
// ---- /api/system/i2c-scan: every address that answers, to check the wiring of add-on modules ----
esp_err_t i2c_scan_handler(httpd_req_t *req) {
    // Address probes only, nothing is written to a device. The names are guesses by address.
    const auto guess = [](int address) {
        if (address == 0x1A) return "WM8960";
        if (address == 0x10 || address == 0x11) return "ES8388";
        if (address == 0x18) return "ES8311";
        if (address == 0x3C || address == 0x3D) return "SSD1306";
        if (address >= 0x48 && address <= 0x4B) return "ADS1115";
        if (address == 0x14 || address == 0x5D) return "GT911 touch";
        if (address >= 0x58 && address <= 0x5F) return "GP8413";
        return "";
    };
    cJSON *root = cJSON_CreateObject();
    cJSON *buses = cJSON_AddArrayToObject(root, "buses");
    for (int port = 0; port < 2; ++port) {
        i2c_master_bus_handle_t bus = Board::get_i2c_bus_handle(port);
        if (bus == nullptr) continue;
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddItemToArray(buses, entry);
        cJSON_AddNumberToObject(entry, "port", port);
        cJSON *devices = cJSON_AddArrayToObject(entry, "devices");
        int timeouts = 0; // SDA or SCL held low: every probe would time out
        for (int address = 0x08; address <= 0x77 && timeouts < 3; ++address) {
            const esp_err_t err = i2c_master_probe(bus, static_cast<uint16_t>(address), 20);
            timeouts = err == ESP_ERR_TIMEOUT ? timeouts + 1 : 0;
            if (err != ESP_OK) continue;
            cJSON *device = cJSON_CreateObject();
            cJSON_AddNumberToObject(device, "address", address);
            cJSON_AddStringToObject(device, "name", guess(address));
            cJSON_AddItemToArray(devices, device);
        }
        cJSON_AddBoolToObject(entry, "stuck", timeouts >= 3);
    }
    return send_json(req, root);
}
#endif

// ---- /api/settings/midi (features/midi/midi_settings.hpp) ----

struct MidiSwitch {
    const char *key;
    Feature::Midi::Flag flag;
};
constexpr MidiSwitch kMidiSwitches[] = {
    {"computerPort", Feature::Midi::kComputerPort}, {"externalClock", Feature::Midi::kExternalClock},
    {"sendClock", Feature::Midi::kSendClock},       {"sendPlayed", Feature::Midi::kSendPlayed},
    {"thru", Feature::Midi::kThru},                 {"ccFeedback", Feature::Midi::kCcFeedback},
    {"programChange", Feature::Midi::kProgramChange},
};

esp_err_t midi_settings_get_handler(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    for (const MidiSwitch &entry : kMidiSwitches)
        cJSON_AddBoolToObject(root, entry.key, Feature::Midi::enabled(entry.flag));
    cJSON_AddNumberToObject(root, "programChannel", Feature::Midi::program_channel()); // 0 = all
    cJSON_AddBoolToObject(root, "hasComputerPort", Feature::Midi::kHasComputerPort);
    cJSON_AddBoolToObject(root, "computerPortActive", Feature::Midi::computer_port_active());
    return send_json(req, root);
}

// Changes the switches that the object names and answers like GET.
esp_err_t midi_settings_post_handler(httpd_req_t *req) {
    cJSON *root = receive_json_object(req);
    if (root == nullptr) return ESP_FAIL;
    uint8_t mask = 0, values = 0;
    for (const MidiSwitch &entry : kMidiSwitches) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, entry.key);
        if (!cJSON_IsBool(value)) continue;
        mask |= entry.flag;
        if (cJSON_IsTrue(value)) values |= entry.flag;
    }
    const cJSON *channel = cJSON_GetObjectItemCaseSensitive(root, "programChannel");
    if (cJSON_IsNumber(channel)) Feature::Midi::set_program_channel(channel->valueint);
    cJSON_Delete(root);
    Feature::Midi::change(mask, values);
    return midi_settings_get_handler(req);
}

// ---- /api/programs (program_table.hpp): {"programs":{"5":"Name"}} ----

esp_err_t programs_get_handler(httpd_req_t *req) {
    const presetnames::List names;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "programs", programs::toJson(&names));
    return send_json(req, root);
}

// {"name":"Moog","number":5} gives the number to that preset (0 = none), {"numberAll":true} numbers all of them.
esp_err_t programs_post_handler(httpd_req_t *req) {
    cJSON *root = receive_json_object(req);
    if (root == nullptr) return ESP_FAIL;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON *number = cJSON_GetObjectItemCaseSensitive(root, "number");
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "numberAll"))) programs::numberAll();
    else if (cJSON_IsString(name) && cJSON_IsNumber(number)) programs::assign(name->valuestring, number->valueint);
    cJSON_Delete(root);
    return programs_get_handler(req);
}

// ---- /api/crash (features/system/crash_report.hpp) ----

esp_err_t crash_get_handler(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    const Feature::Crash::Report *report = Feature::Crash::report();
    cJSON_AddBoolToObject(root, "present", report != nullptr);
    if (report != nullptr) {
        cJSON_AddBoolToObject(root, "seen", report->seen);
        cJSON_AddBoolToObject(root, "dump", report->has_dump);
        cJSON_AddStringToObject(root, "title", report->title);
        cJSON_AddStringToObject(root, "detail", report->detail);
        cJSON_AddStringToObject(root, "task", report->task);
        cJSON_AddStringToObject(root, "version", report->version);
        if (report->processor) {
            const std::pair<const char *, uint32_t> registers[] = {
                {"pc", report->pc}, {"ra", report->ra}, {"cause", report->cause}, {"address", report->address}};
            for (const auto &[key, value] : registers) {
                char hex[12];
                snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(value));
                cJSON_AddStringToObject(root, key, hex);
            }
        }
    }
    return send_json(req, root);
}

// {"seen":true} closes the hint, {"delete":true} forgets the report with its core dump.
esp_err_t crash_post_handler(httpd_req_t *req) {
    cJSON *root = receive_json_object(req);
    if (root == nullptr) return ESP_FAIL;
    const bool remove = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "delete"));
    const bool seen = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "seen"));
    cJSON_Delete(root);
    if (remove) {
        const presetactions::detail::MutedOutput muted;
        Feature::Crash::remove();
    } else if (seen) {
        Feature::Crash::mark_seen();
    }
    return crash_get_handler(req);
}

// The core dump as it is in flash, for esp-coredump.
esp_err_t crash_dump_handler(httpd_req_t *req) {
    size_t address = 0, size = 0;
    const Feature::Crash::Report *report = Feature::Crash::report();
    if (report == nullptr || !report->has_dump || esp_core_dump_image_get(&address, &size) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no core dump");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"espressynth-coredump.bin\"");
    char chunk[512];
    for (size_t offset = 0; offset < size; offset += sizeof(chunk)) {
        const size_t length = std::min(sizeof(chunk), size - offset);
        if (esp_flash_read(nullptr, chunk, address + offset, length) != ESP_OK ||
            httpd_resp_send_chunk(req, chunk, length) != ESP_OK)
            return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

// From a task of its own, so that the response still leaves the device.
void restart_soon(bool for_flashing = false) {
    const auto restart = [](void *flashing) {
        vTaskDelay(pdMS_TO_TICKS(500));
        save_pending_state();
        if (flashing != nullptr) Feature::Midi::restart_for_flashing();
        esp_restart();
    };
    if (xTaskCreatePinnedToCore(restart, "web_restart", 6144, reinterpret_cast<void *>(static_cast<uintptr_t>(for_flashing)), 3, nullptr, 0) != pdPASS)
        esp_restart();
}

// "?flashing=1": the USB port is the console for one start, so that the device can be flashed.
esp_err_t restart_handler(httpd_req_t *req) {
    char query[24] = {}, value[4] = {};
    const bool for_flashing = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
                              httpd_query_key_value(query, "flashing", value, sizeof(value)) == ESP_OK && value[0] == '1';
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"restarting\":true}");
    restart_soon(for_flashing);
    return ESP_OK;
}

// ---- /api/update (features/update/update_manager.hpp) ----

esp_err_t update_get_handler(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    char hosted[16];
    Feature::Update::c6_version(hosted, sizeof(hosted));
    cJSON_AddStringToObject(root, "version", kAppInfo.version);
    cJSON_AddStringToObject(root, "gitVersion", esp_app_get_description()->version);
    cJSON_AddStringToObject(root, "board", kAppInfo.board);
    cJSON_AddStringToObject(root, "chip", kAppInfo.chip);
    cJSON_AddStringToObject(root, "hosted", hosted);
    cJSON_AddStringToObject(root, "slot", esp_ota_get_running_partition()->label);
    cJSON_AddBoolToObject(root, "starting", Feature::Update::pending_verify());
    const bool failed = Feature::Update::other_failed();
    cJSON_AddBoolToObject(root, "otherFailed", failed); // the last update did not start properly
    AppInfo previous;
    if (!failed && Feature::Update::other_info(&previous))
        cJSON_AddStringToObject(root, "previous", previous.version);
    else
        cJSON_AddNullToObject(root, "previous");
    return send_json_object(req, root);
}

// Answers and, without an error, restarts into the selected version.
esp_err_t finish_update(httpd_req_t *req, const char *error) {
    httpd_resp_set_type(req, "application/json");
    if (error == nullptr) {
        httpd_resp_sendstr(req, "{\"restarting\":true}");
        restart_soon();
        return ESP_OK;
    }
    char json[160];
    snprintf(json, sizeof(json), "{\"error\":\"%s\"}", error);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, json);
    return ESP_OK; // the server then reads what is left of the file, so the browser gets the answer
}

esp_err_t update_post_handler(httpd_req_t *req) {
    if (!Feature::Update::same_origin(req)) return finish_update(req, "only the device's own page may update it");
    save_pending_state();
    engine().setOutputMuted(true); // flash writes stall the audio, and it would restart anyway
    // Erasing and writing flash keeps core 0 busy; the display with the progress goes first (LVGL
    // task: priority 4).
    const UBaseType_t priority = uxTaskPriorityGet(nullptr);
    vTaskPrioritySet(nullptr, 2);
    const char *error = Feature::Update::receive_update(req);
    vTaskPrioritySet(nullptr, priority);
    if (error != nullptr) engine().setOutputMuted(false);
    return finish_update(req, error);
}

esp_err_t update_previous_handler(httpd_req_t *req) {
    if (!Feature::Update::same_origin(req)) return finish_update(req, "only the device's own page may update it");
    return finish_update(req, Feature::Update::select_previous());
}

// ---- /api/system/gpio, /api/settings/gpio ----

// Valid pin range + reserved pins (Board::is_pin_reserved / WM8960) + this device's currently
// configured Digital In/Out pins (GpioSettings.h) - the Settings dialog computes "free" pins
// as validRange minus reserved minus configured-by-a-different-pin. Static/compile-time data
// plus one small dynamic list - cheap enough for a plain GET, same reasoning as
// i2c_devices_handler/masterclock_handler.
esp_err_t gpio_info_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[2048]; // reserved[] can list every SoC pin, configured[] up to kMaxGpioEntries
    int len = snprintf(json, sizeof(json), "{\"minPin\":0,\"maxPin\":%d,\"reserved\":[",
                        SOC_GPIO_PIN_COUNT - 1);
    bool first = true;
    for (int pin = 0; pin < SOC_GPIO_PIN_COUNT; ++pin) {
        const auto gpio = static_cast<gpio_num_t>(pin);
        if (!GPIO_IS_VALID_GPIO(gpio) ||
            (!Feature::IO::is_pin_reserved_for_gpio_settings(gpio) && pin != Feature::LedStrip::settings().pin)) continue;
        len += snprintf(json + len, sizeof(json) - static_cast<size_t>(len), "%s%d", first ? "" : ",", pin);
        first = false;
    }
    len += snprintf(json + len, sizeof(json) - static_cast<size_t>(len), "],\"configured\":[");
    first = true;
    const auto &gs = Feature::IO::gpioSettings();
    for (uint8_t i = 0; i < gs.count; ++i) {
        len += snprintf(json + len, sizeof(json) - static_cast<size_t>(len),
                         "%s{\"pin\":%d,\"direction\":\"%s\",\"pull\":\"%s\",\"invert\":%s}", first ? "" : ",",
                         gs.entries[i].pin,
                         gs.entries[i].direction == Feature::IO::GpioDirection::Output ? "out" : "in",
                         gs.entries[i].pull == Feature::IO::GpioPull::Up ? "up" :
                         gs.entries[i].pull == Feature::IO::GpioPull::Down ? "down" : "none",
                         gs.entries[i].invert ? "true" : "false");
        first = false;
    }
    snprintf(json + len, sizeof(json) - static_cast<size_t>(len), "]}");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// One-shot hydration for the Settings dialog's GPIO section (GpioSettings.h) - same "plain
// GET, no WS handshake race" reasoning as device_settings_handler above. Saved via the
// "@gpioSettings" paramUpdate branch in the /ws handler below, not a POST here.
esp_err_t gpio_settings_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    char json[1536]; // up to kMaxGpioEntries entries
    const int n = Feature::IO::formatGpioSettingsJson(json, sizeof(json));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(json)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

esp_err_t memory_diagnostics_handler(httpd_req_t *req) {
    memorydiag::State state;
    memorydiag::read(state);
    const memorydiag::HeapSnapshot current = memorydiag::snapshot();

    httpd_resp_set_type(req, "application/json");
    char json[1024];
    int length = snprintf(
        json, sizeof(json),
        "{\"generation\":%" PRIu32 ",\"phase\":\"%s\",\"phaseId\":%u,\"inProgress\":%s,\"success\":%s,"
        "\"current\":{\"internalFree\":%" PRIu32 ",\"internalLargest\":%" PRIu32 ",\"internalMinimum\":%" PRIu32
        ",\"psramFree\":%" PRIu32 ",\"psramLargest\":%" PRIu32 ",\"psramMinimum\":%" PRIu32
        ",\"synthStackHighWaterBytes\":%" PRIu32 "},"
        "\"lvgl\":{\"total\":%" PRIu32 ",\"used\":%" PRIu32 ",\"maxUsed\":%" PRIu32 ",\"fragPct\":%u},"
        "\"graph\":{\"instances\":%" PRIu32 ",\"nodeInstanceBytes\":%" PRIu32 ",\"blockBuffers\":%" PRIu32
        ",\"blockBufferBytes\":%" PRIu32 ",\"instancesInternal\":%s,\"outputPsramFallbacks\":%" PRIu32
        "},\"phases\":{",
        state.generation, memorydiag::phaseName(state.phase), static_cast<unsigned>(state.phase),
        state.inProgress ? "true" : "false", state.success ? "true" : "false", current.internalFree,
        current.internalLargest, current.internalMinimum, current.psramFree, current.psramLargest,
        current.psramMinimum, current.synthStackHighWaterBytes,
        current.lvglTotal, current.lvglUsed, current.lvglMaxUsed, static_cast<unsigned>(current.lvglFragPct),
        state.graph.instanceCount,
        state.graph.nodeInstanceBytes, state.graph.blockBufferCount, state.graph.blockBufferBytes,
        state.graph.instancesInternal ? "true" : "false", state.graph.outputPsramFallbacks);
    if (length < 0 || static_cast<size_t>(length) >= sizeof(json) ||
        httpd_resp_send_chunk(req, json, static_cast<ssize_t>(length)) != ESP_OK) {
        return ESP_FAIL;
    }

    bool first = true;
    for (uint8_t i = 0; i < static_cast<uint8_t>(memorydiag::ReloadPhase::Count); ++i) {
        if ((state.validPhaseMask & (1U << i)) == 0) continue;
        const auto phase = static_cast<memorydiag::ReloadPhase>(i);
        const memorydiag::HeapSnapshot &snap = state.phases[i];
        length = snprintf(json, sizeof(json),
                           "%s\"%s\":{\"internalFree\":%" PRIu32 ",\"internalLargest\":%" PRIu32
                           ",\"internalMinimum\":%" PRIu32 ",\"psramFree\":%" PRIu32 ",\"psramLargest\":%" PRIu32
                           ",\"psramMinimum\":%" PRIu32 ",\"synthStackHighWaterBytes\":%" PRIu32 "}",
                           first ? "" : ",", memorydiag::phaseName(phase), snap.internalFree, snap.internalLargest,
                           snap.internalMinimum, snap.psramFree, snap.psramLargest, snap.psramMinimum,
                           snap.synthStackHighWaterBytes);
        if (length < 0 || static_cast<size_t>(length) >= sizeof(json) ||
            httpd_resp_send_chunk(req, json, static_cast<ssize_t>(length)) != ESP_OK) {
            return ESP_FAIL;
        }
        first = false;
    }
    constexpr uint32_t dmaCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    length = snprintf(json, sizeof(json),
                      "},\"dma\":{\"free\":%u,\"largest\":%u},\"audio\":{\"overruns\":%" PRIu32
                      ",\"midiDrops\":%" PRIu32 "},\"tasks\":[",
                      static_cast<unsigned>(heap_caps_get_free_size(dmaCaps)),
                      static_cast<unsigned>(heap_caps_get_largest_free_block(dmaCaps)),
                      engine().renderOverrunCount(), engine().midiDropCount());
    if (length < 0 || static_cast<size_t>(length) >= sizeof(json) ||
        httpd_resp_send_chunk(req, json, length) != ESP_OK) return ESP_FAIL;
#if defined(CONFIG_FREERTOS_USE_TRACE_FACILITY)
    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + 8;
    auto *tasks = static_cast<TaskStatus_t *>(heap_caps_calloc(capacity, sizeof(TaskStatus_t),
                                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (tasks == nullptr) return ESP_ERR_NO_MEM;
    const UBaseType_t count = uxTaskGetSystemState(tasks, capacity, nullptr);
    esp_err_t sendResult = ESP_OK;
    for (UBaseType_t i = 0; i < count && sendResult == ESP_OK; ++i) {
        length = snprintf(json, sizeof(json), "%s{\"name\":\"%s\",\"stackFree\":%u}",
                          i == 0 ? "" : ",", tasks[i].pcTaskName,
                          static_cast<unsigned>(tasks[i].usStackHighWaterMark));
        if (length < 0 || static_cast<size_t>(length) >= sizeof(json)) sendResult = ESP_FAIL;
        else sendResult = httpd_resp_send_chunk(req, json, length);
    }
    heap_caps_free(tasks);
    if (sendResult != ESP_OK) return sendResult;
#endif
    if (httpd_resp_send_chunk(req, "]}", 2) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, nullptr, 0);
}

// ---- /ws ----

void log_client_connected(httpd_req_t *req) {
    ESP_LOGI(WEB_API_TAG, "WebSocket client connected (fd=%d)", httpd_req_to_sockfd(req));
}

esp_err_t websocket_handler(httpd_req_t *req) {
    if (req->method == HTTP_GET) {
        // GET on a ws:// URI only fires once, for the upgrade handshake - esp_http_server has
        // already completed it by the time we get here.
        log_client_connected(req);
        return ESP_OK;
    }

    httpd_ws_frame_t frame = {};
    esp_err_t ret = httpd_ws_recv_frame(req, &frame, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(WEB_API_TAG, "WebSocket frame length could not be read: %s", esp_err_to_name(ret));
        return ret;
    }
    if (frame.len == 0) return ESP_OK; // control frame (ping/pong/close) without payload
    if (frame.len > kMaxWsFrameLen) return ESP_ERR_INVALID_SIZE; // httpd closes the unread session

    // +1 for a trailing NUL so a text payload can be logged/parsed as a C string.
    auto *payload = static_cast<uint8_t *>(heap_caps_malloc(frame.len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (payload == nullptr) return ESP_ERR_NO_MEM;
    frame.payload = payload;
    ret = httpd_ws_recv_frame(req, &frame, frame.len);
    if (ret == ESP_OK && frame.type == HTTPD_WS_TYPE_TEXT) {
        payload[frame.len] = '\0';
        ESP_LOGD(WEB_API_TAG, "WebSocket message: %s", reinterpret_cast<char *>(payload));

        bool handled_locally = false;
        cJSON *root = cJSON_Parse(reinterpret_cast<char *>(payload));
        if (root != nullptr) {
            cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
            if (cJSON_IsString(type) && strcmp(type->valuestring, "mcpHello") == 0) {
                // The editor offers itself as the one that carries out MCP requests.
                mcp::executor_fd.store(httpd_req_to_sockfd(req));
                mcp::random_hex(mcp::session, 32);
                char ready[120];
                snprintf(ready, sizeof(ready), "{\"type\":\"mcpReady\",\"enabled\":%s,\"session\":\"%s\"}",
                         synth::deviceSettings().mcpEnabled ? "true" : "false", mcp::session);
                httpd_ws_frame_t ready_frame = {};
                ready_frame.type = HTTPD_WS_TYPE_TEXT;
                ready_frame.payload = reinterpret_cast<uint8_t *>(ready);
                ready_frame.len = strlen(ready);
                httpd_ws_send_frame(req, &ready_frame);
                handled_locally = true;
            }
            if (cJSON_IsString(type) && strcmp(type->valuestring, "midiTest") == 0) {
                cJSON *midi_type = cJSON_GetObjectItemCaseSensitive(root, "midiType");
                cJSON *channel = cJSON_GetObjectItemCaseSensitive(root, "channel");
                cJSON *note = cJSON_GetObjectItemCaseSensitive(root, "note");
                cJSON *velocity = cJSON_GetObjectItemCaseSensitive(root, "velocity");
                if (cJSON_IsString(midi_type) && cJSON_IsNumber(channel) && cJSON_IsNumber(note) &&
                    cJSON_IsNumber(velocity) && channel->valueint >= 0 && channel->valueint < 16 &&
                    note->valueint >= 0 && note->valueint < 128 && velocity->valueint >= 0 &&
                    velocity->valueint < 128) {
                    // "cc": note = controller number, velocity = value (same path as a hardware CC).
                    // "pitch_bend": note = low, velocity = high 7 bits.
                    const bool on = strcmp(midi_type->valuestring, "note_on") == 0;
                    const bool bend = strcmp(midi_type->valuestring, "pitch_bend") == 0;
                    const bool cc = bend || strcmp(midi_type->valuestring, "cc") == 0;
                    const uint8_t status = static_cast<uint8_t>((bend ? 0xE0 : cc ? 0xB0 : on ? 0x90 : 0x80) | channel->valueint);
                    const uint8_t data1 = static_cast<uint8_t>(note->valueint);
                    const uint8_t data2 = static_cast<uint8_t>(velocity->valueint);
                    dispatch_midi(status, data1, data2);
                    Feature::Midi::played(status, data1, data2);
                    if (bend || !cc) HeldNotes::track(req, status, data1, data2);

                    if (cc) {
                        // Reaches every browser through the same coalescing broadcast as a
                        // real controller's CC, so this also exercises that path.
                        broadcast_midi_event(status, data1, data2);
                    } else {
                        UsbMidiEvent event = from_transport(status, data1, data2);
                        char midi_json[256];
                        if (event.toJson(midi_json, sizeof(midi_json),
                                          static_cast<uint32_t>(esp_timer_get_time() / 1000),
                                          "Web MIDI test") > 0) {
                            httpd_ws_frame_t reply = {};
                            reply.type = HTTPD_WS_TYPE_TEXT;
                            reply.payload = reinterpret_cast<uint8_t *>(midi_json);
                            reply.len = strlen(midi_json);
                            httpd_ws_send_frame(req, &reply);
                        }
                    }
                    handled_locally = true;
                }
            } else if (cJSON_IsString(type) && strcmp(type->valuestring, "paramUpdate") == 0) {
                // Master Clock (MasterClock.h) is engine-global, not part of
                // the live graph - handled right here on the httpd worker
                // task instead of going through live_param_queue() to the
                // audio render task below, so its flash write (Save/Learn,
                // infrequent) never risks blocking a real-time audio block.
                cJSON *widget_id = cJSON_GetObjectItemCaseSensitive(root, "widgetId");
                cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "params");
                if (cJSON_IsString(widget_id) && strcmp(widget_id->valuestring, "@transport") == 0 &&
                    cJSON_IsObject(params)) {
                    const cJSON *run = cJSON_GetObjectItemCaseSensitive(params, "run");
                    if (cJSON_IsBool(run)) synth::transport().requestRun(cJSON_IsTrue(run));
                    handled_locally = true;
                } else if (cJSON_IsString(widget_id) && strcmp(widget_id->valuestring, "@masterClock") == 0 &&
                    cJSON_IsObject(params)) {
                    auto &mc = synth::masterClock();
                    cJSON *bpm = cJSON_GetObjectItemCaseSensitive(params, "bpm");
                    cJSON *maxBpm = cJSON_GetObjectItemCaseSensitive(params, "maxBpm");
                    cJSON *round = cJSON_GetObjectItemCaseSensitive(params, "round");
                    cJSON *cc = cJSON_GetObjectItemCaseSensitive(params, "cc");
                    cJSON *channel = cJSON_GetObjectItemCaseSensitive(params, "channel");
                    if (cJSON_IsNumber(bpm) && bpm->valuedouble >= 0.0) mc.bpm = static_cast<float>(bpm->valuedouble);
                    if (cJSON_IsNumber(maxBpm) && maxBpm->valuedouble > 0.0) mc.maxBpm = static_cast<float>(maxBpm->valuedouble);
                    if (cJSON_IsBool(round)) mc.roundBpm = cJSON_IsTrue(round);
                    if (cJSON_IsNumber(cc)) mc.midiCc = cc->valueint;
                    if (cJSON_IsNumber(channel)) mc.midiChannel = channel->valueint;
                    // "live": the header BPM slider while dragging - RAM only, no flash write per
                    // step; its release sends the final value without "live" and that one saves.
                    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "live"))) {
                        request_master_clock_save(); // written in the next output pause
                    }
                    handled_locally = true;
                } else if (cJSON_IsString(widget_id) && strcmp(widget_id->valuestring, "@controlStride") == 0 &&
                           cJSON_IsObject(params)) {
                    // Preset-wide Quality/Performance mode (ControlStride.h). Applied live
                    // here; persisted with the preset's own save like the BPM.
                    cJSON *stride = cJSON_GetObjectItemCaseSensitive(params, "stride");
                    if (cJSON_IsNumber(stride)) synth::controlStride() = synth::clampControlStride(stride->valueint);
                    handled_locally = true;
                } else if (cJSON_IsString(widget_id) && strcmp(widget_id->valuestring, "@deviceSettings") == 0 &&
                           cJSON_IsObject(params)) {
                    // Device name, preset-nav/master-volume Learn bindings (DeviceSettings.h) - same
                    // "engine-global, not a graph widget, save right here off the render
                    // task" reasoning as @masterClock above.
                    auto &ds = synth::deviceSettings();
                    cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
                    cJSON *prevCc = cJSON_GetObjectItemCaseSensitive(params, "prevCc");
                    cJSON *prevChannel = cJSON_GetObjectItemCaseSensitive(params, "prevChannel");
                    cJSON *nextCc = cJSON_GetObjectItemCaseSensitive(params, "nextCc");
                    cJSON *nextChannel = cJSON_GetObjectItemCaseSensitive(params, "nextChannel");
                    if (cJSON_IsString(name)) {
                        snprintf(ds.name, sizeof(ds.name), "%s", name->valuestring);
                        for (char &c : ds.name)
                            if (c == '"' || c == '\\') c = '\''; // the settings file is written without escaping
#if defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_ETHERNET)
                        Feature::Net::update_name();
#endif
                    }
                    if (cJSON_IsNumber(prevCc)) ds.prevCc = prevCc->valueint;
                    if (cJSON_IsNumber(prevChannel)) ds.prevChannel = prevChannel->valueint;
                    if (cJSON_IsNumber(nextCc)) ds.nextCc = nextCc->valueint;
                    if (cJSON_IsNumber(nextChannel)) ds.nextChannel = nextChannel->valueint;
                    cJSON *volume = cJSON_GetObjectItemCaseSensitive(params, "volume");
                    cJSON *volumeCc = cJSON_GetObjectItemCaseSensitive(params, "volumeCc");
                    cJSON *volumeChannel = cJSON_GetObjectItemCaseSensitive(params, "volumeChannel");
                    if (cJSON_IsNumber(volumeCc)) ds.volumeCc = volumeCc->valueint >= 0 && volumeCc->valueint <= 127 ? volumeCc->valueint : -1;
                    if (cJSON_IsNumber(volumeChannel)) ds.volumeChannel = volumeChannel->valueint >= 0 && volumeChannel->valueint <= 15 ? volumeChannel->valueint : -1;
                    // The UI may set the volume even with a learned CC: last writer (knob or UI) wins.
                    if (cJSON_IsNumber(volume)) ds.volume = synth::clampDeviceVolume(static_cast<float>(volume->valuedouble));
                    // "Autosave" toggle next to the preset selector (ParamJournal.hpp).
                    cJSON *paramAutosave = cJSON_GetObjectItemCaseSensitive(params, "paramAutosave");
                    if (cJSON_IsBool(paramAutosave)) ds.paramAutosave = cJSON_IsTrue(paramAutosave);
                    // MCP access (mcp_post_handler): switch + token; the token is made when first needed.
                    cJSON *mcpEnabled = cJSON_GetObjectItemCaseSensitive(params, "mcpEnabled");
                    if (cJSON_IsBool(mcpEnabled)) ds.mcpEnabled = cJSON_IsTrue(mcpEnabled);
                    if (ds.mcpEnabled) mcp::ensure_token(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "mcpRegenerate")));
                    // "live": header VOL slider while dragging - RAM only, saved on release.
                    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "live"))) {
                        request_device_settings_save(); // written in the next output pause
                    }
                    // WS2812 string pin/count - persisted only, applied at the next boot.
                    cJSON *ledPin = cJSON_GetObjectItemCaseSensitive(params, "ledPin");
                    cJSON *ledCount = cJSON_GetObjectItemCaseSensitive(params, "ledCount");
                    if (cJSON_IsNumber(ledPin) || cJSON_IsNumber(ledCount)) {
                        auto &led = Feature::LedStrip::settings();
                        if (cJSON_IsNumber(ledPin)) {
                            const int pin = ledPin->valueint;
                            const bool usable = pin >= 0 && pin < SOC_GPIO_PIN_COUNT &&
                                                GPIO_IS_VALID_OUTPUT_GPIO(static_cast<gpio_num_t>(pin)) &&
                                                !Feature::IO::is_pin_reserved_for_gpio_settings(static_cast<gpio_num_t>(pin)) &&
                                                Feature::IO::findGpioEntry(static_cast<int8_t>(pin)) == nullptr;
                            led.pin = usable ? static_cast<int8_t>(pin) : -1;
                        }
                        if (cJSON_IsNumber(ledCount)) {
                            const int count = ledCount->valueint;
                            led.count = static_cast<uint16_t>(count < 0 ? 0 : count > Feature::LedStrip::kMaxLeds ? Feature::LedStrip::kMaxLeds : count);
                        }
                        Feature::LedStrip::save_settings_to_fs();
                    }
                    handled_locally = true;
                } else if (cJSON_IsString(widget_id) && strcmp(widget_id->valuestring, "@gpioSettings") == 0 &&
                           cJSON_IsObject(params)) {
                    // GPIO pin table (GpioSettings.h) - engine-global, not a graph widget, same
                    // "save right here off the render task" reasoning as @masterClock above.
                    // gpio_config() itself is a fast, non-blocking register op - safe to call
                    // directly on the httpd worker thread, same class of call as Board::init()'s
                    // own gpio_config() at boot.
                    auto &gs = Feature::IO::gpioSettings();
                    cJSON *entries = cJSON_GetObjectItemCaseSensitive(params, "entries");
                    if (cJSON_IsArray(entries)) {
                        gs.count = 0;
                        cJSON *entry;
                        cJSON_ArrayForEach(entry, entries) {
                            if (gs.count >= Feature::IO::kMaxGpioEntries) break;
                            cJSON *pin = cJSON_GetObjectItemCaseSensitive(entry, "pin");
                            cJSON *dir = cJSON_GetObjectItemCaseSensitive(entry, "direction");
                            cJSON *pull = cJSON_GetObjectItemCaseSensitive(entry, "pull");
                            cJSON *invert = cJSON_GetObjectItemCaseSensitive(entry, "invert");
                            if (!cJSON_IsNumber(pin)) continue;
                            if (Feature::Hardware::pin_owner(pin->valueint) != nullptr) continue;
                            Feature::IO::GpioEntry &e = gs.entries[gs.count++];
                            e.pin = static_cast<int8_t>(pin->valueint);
                            e.direction = (cJSON_IsString(dir) && strcmp(dir->valuestring, "out") == 0)
                                              ? Feature::IO::GpioDirection::Output
                                              : Feature::IO::GpioDirection::Input;
                            e.pull = (cJSON_IsString(pull) && strcmp(pull->valuestring, "up") == 0)
                                         ? Feature::IO::GpioPull::Up
                                     : (cJSON_IsString(pull) && strcmp(pull->valuestring, "down") == 0)
                                         ? Feature::IO::GpioPull::Down
                                         : Feature::IO::GpioPull::None;
                            e.invert = cJSON_IsTrue(invert);
                        }
                    }
                    Feature::IO::apply_gpio_settings();
                    request_gpio_settings_save(); // written in the next output pause
                    handled_locally = true;
                }
            } else if (cJSON_IsString(type) && strcmp(type->valuestring, "filesInfo") == 0) {
                cJSON *volume_item = cJSON_GetObjectItemCaseSensitive(root, "volume");
                const bool is_sd = cJSON_IsString(volume_item) && strcmp(volume_item->valuestring, "sd") == 0;
                const char *volume_str = is_sd ? "sd" : "flash";
                char info_json[192];
                build_files_info_json(is_sd ? ExplorerVolume::Sd : ExplorerVolume::Flash, volume_str, info_json,
                                       sizeof(info_json));
                httpd_ws_frame_t reply = {};
                reply.type = HTTPD_WS_TYPE_TEXT;
                reply.payload = reinterpret_cast<uint8_t *>(info_json);
                reply.len = strlen(info_json);
                httpd_ws_send_frame(req, &reply);
                handled_locally = true;
            }
            // Forward everything else (currently only "paramUpdate"/"panic") to the engine's
            // render task as the already parsed tree - the httpd worker never touches the live
            // graph, and the render task never parses or frees JSON (LiveParamMsg.h).
            if (!handled_locally && frame.len < liveparam::kMaxJsonLen) {
                liveparam::post(live_param_queue(), root); // takes ownership of root
            } else {
                cJSON_Delete(root);
            }
        }
    }
    free(payload);
    return ret;
}

} // namespace

/**
 * @brief Registers the synth engine's WS + REST routes on Feature::Web's shared httpd server.
 *        Call between Feature::Web::begin() and Feature::Web::register_catch_all() - see both
 *        their comments for why the order matters.
 */
inline void register_web_routes() {
    httpd_handle_t server = Feature::Web::handle();
    if (server == nullptr) return;

    static const httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = &websocket_handler,
        .user_ctx = nullptr,
        .is_websocket = true,
        .handle_ws_control_frames = false,
        .supported_subprotocol = nullptr,
    };
    httpd_register_uri_handler(server, &ws_uri);

    static const httpd_uri_t preset_get_uri = {
        .uri = "/api/preset", .method = HTTP_GET, .handler = &preset_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &preset_get_uri);

    static const httpd_uri_t preset_post_uri = {
        .uri = "/api/preset", .method = HTTP_POST, .handler = &preset_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &preset_post_uri);

    static const httpd_uri_t preset_live_uri = {
        .uri = "/api/preset/live", .method = HTTP_GET, .handler = &preset_live_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &preset_live_uri);

    static const httpd_uri_t preset_select_uri = {
        .uri = "/api/preset/select", .method = HTTP_POST, .handler = &preset_select_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false,
        .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &preset_select_uri);

    static const httpd_uri_t preset_delete_uri = {
        .uri = "/api/preset/delete", .method = HTTP_POST, .handler = &preset_delete_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false,
        .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &preset_delete_uri);

    static const httpd_uri_t preset_rename_uri = {
        .uri = "/api/preset/rename", .method = HTTP_POST, .handler = &preset_rename_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false,
        .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &preset_rename_uri);

    static const httpd_uri_t mcp_post_uri = {
        .uri = "/mcp", .method = HTTP_POST, .handler = &mcp_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &mcp_post_uri);
    static const httpd_uri_t mcp_get_uri = {
        .uri = "/mcp", .method = HTTP_GET, .handler = &mcp_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &mcp_get_uri);
    static const httpd_uri_t mcp_reply_uri = {
        .uri = "/api/mcp/reply", .method = HTTP_POST, .handler = &mcp_reply_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &mcp_reply_uri);

    static const httpd_uri_t presets_list_uri = {
        .uri = "/api/presets", .method = HTTP_GET, .handler = &presets_list_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &presets_list_uri);

    static const httpd_uri_t backup_export_uri = {
        .uri = "/api/backup", .method = HTTP_GET, .handler = &backup_export_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &backup_export_uri);

    static const httpd_uri_t backup_restore_uri = {
        .uri = "/api/backup/restore", .method = HTTP_POST, .handler = &backup_restore_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false,
        .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &backup_restore_uri);

    static const httpd_uri_t samples_list_uri = {
        .uri = "/api/samples", .method = HTTP_GET, .handler = &samples_list_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &samples_list_uri);

    static const httpd_uri_t soundfonts_list_uri = {
        .uri = "/api/soundfonts", .method = HTTP_GET, .handler = &soundfonts_list_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &soundfonts_list_uri);

    static const httpd_uri_t files_list_uri = {
        .uri = "/api/files/list", .method = HTTP_GET, .handler = &files_list_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &files_list_uri);

    static const httpd_uri_t files_upload_uri = {
        .uri = "/api/files/upload", .method = HTTP_POST, .handler = &files_upload_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &files_upload_uri);

    static const httpd_uri_t files_delete_uri = {
        .uri = "/api/files/delete", .method = HTTP_POST, .handler = &files_delete_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &files_delete_uri);

    static const httpd_uri_t files_download_uri = {
        .uri = "/api/files/download", .method = HTTP_GET, .handler = &files_download_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &files_download_uri);

    static const httpd_uri_t files_rename_uri = {
        .uri = "/api/files/rename", .method = HTTP_POST, .handler = &files_rename_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &files_rename_uri);

    static const httpd_uri_t midi_devices_uri = {
        .uri = "/api/midi/devices", .method = HTTP_GET, .handler = &midi_devices_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &midi_devices_uri);

    static const httpd_uri_t version_uri = {
        .uri = "/api/version", .method = HTTP_GET, .handler = &version_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &version_uri);

#if defined(CONFIG_CROWPANEL_BATTERY_STATUS)
    static const httpd_uri_t battery_uri = {
        .uri = "/api/battery", .method = HTTP_GET, .handler = &battery_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &battery_uri);
#endif

    static const httpd_uri_t i2c_devices_uri = {
        .uri = "/api/system/i2c", .method = HTTP_GET, .handler = &i2c_devices_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &i2c_devices_uri);

    static const httpd_uri_t masterclock_uri = {
        .uri = "/api/masterclock", .method = HTTP_GET, .handler = &masterclock_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &masterclock_uri);

    static const httpd_uri_t device_settings_uri = {
        .uri = "/api/settings/device", .method = HTTP_GET, .handler = &device_settings_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &device_settings_uri);

#if defined(CONFIG_APP_ENABLE_WIFI)
    static const httpd_uri_t network_get_uri = {
        .uri = "/api/settings/network", .method = HTTP_GET, .handler = &network_settings_get_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &network_get_uri);
    static const httpd_uri_t network_post_uri = {
        .uri = "/api/settings/network", .method = HTTP_POST, .handler = &network_settings_post_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &network_post_uri);
    static const httpd_uri_t wifi_scan_post_uri = {
        .uri = "/api/wifi/scan", .method = HTTP_POST, .handler = &wifi_scan_start_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &wifi_scan_post_uri);
    static const httpd_uri_t wifi_scan_get_uri = {
        .uri = "/api/wifi/scan", .method = HTTP_GET, .handler = &wifi_scan_result_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &wifi_scan_get_uri);
#endif

    static const httpd_uri_t hardware_get_uri = {
        .uri = "/api/settings/hardware", .method = HTTP_GET, .handler = &hardware_settings_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &hardware_get_uri);

    static const httpd_uri_t hardware_post_uri = {
        .uri = "/api/settings/hardware", .method = HTTP_POST, .handler = &hardware_settings_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &hardware_post_uri);

#if defined(CONFIG_APP_ENABLE_AUDIO)
    static const httpd_uri_t codec_get_uri = {
        .uri = "/api/settings/codec", .method = HTTP_GET, .handler = &codec_settings_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &codec_get_uri);

    static const httpd_uri_t codec_post_uri = {
        .uri = "/api/settings/codec", .method = HTTP_POST, .handler = &codec_settings_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &codec_post_uri);
#endif

#if defined(CONFIG_APP_ENABLE_I2C)
    static const httpd_uri_t i2c_scan_uri = {
        .uri = "/api/system/i2c-scan", .method = HTTP_GET, .handler = &i2c_scan_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &i2c_scan_uri);
#endif

    static const httpd_uri_t midi_get_uri = {
        .uri = "/api/settings/midi", .method = HTTP_GET, .handler = &midi_settings_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &midi_get_uri);

    static const httpd_uri_t midi_post_uri = {
        .uri = "/api/settings/midi", .method = HTTP_POST, .handler = &midi_settings_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &midi_post_uri);

    const auto add = [server](const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *)) {
        const httpd_uri_t route = {.uri = uri, .method = method, .handler = handler, .user_ctx = nullptr,
                                   .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
        httpd_register_uri_handler(server, &route);
    };
    add("/api/settings/controls", HTTP_GET, &panel_settings_get_handler);
    add("/api/settings/controls", HTTP_POST, &panel_settings_post_handler);
    Feature::Panel::detail::s_broadcast = [](const char *json) { broadcast_json(json); };
    Feature::Panel::detail::s_settings_changed = [] { broadcast_json("{\"type\":\"panelSettings\"}"); };
    add("/api/programs", HTTP_GET, &programs_get_handler);
    add("/api/programs", HTTP_POST, &programs_post_handler);
    add("/api/crash", HTTP_GET, &crash_get_handler);
    add("/api/crash", HTTP_POST, &crash_post_handler);
    add("/api/crash/dump", HTTP_GET, &crash_dump_handler);

    static const httpd_uri_t restart_uri = {
        .uri = "/api/system/restart", .method = HTTP_POST, .handler = &restart_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &restart_uri);

    static const httpd_uri_t update_get_uri = {
        .uri = "/api/update", .method = HTTP_GET, .handler = &update_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &update_get_uri);

    static const httpd_uri_t update_post_uri = {
        .uri = "/api/update", .method = HTTP_POST, .handler = &update_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &update_post_uri);

    static const httpd_uri_t update_previous_uri = {
        .uri = "/api/update/previous", .method = HTTP_POST, .handler = &update_previous_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &update_previous_uri);

    static const httpd_uri_t gpio_info_uri = {
        .uri = "/api/system/gpio", .method = HTTP_GET, .handler = &gpio_info_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &gpio_info_uri);

    static const httpd_uri_t gpio_settings_uri = {
        .uri = "/api/settings/gpio", .method = HTTP_GET, .handler = &gpio_settings_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &gpio_settings_uri);

    static const httpd_uri_t memory_diagnostics_uri = {
        .uri = "/api/diagnostics/memory", .method = HTTP_GET, .handler = &memory_diagnostics_handler,
        .user_ctx = nullptr, .is_websocket = false, .handle_ws_control_frames = false,
        .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &memory_diagnostics_uri);

    static const httpd_uri_t wavetable_live_uri = {
        .uri = "/api/wavetable", .method = HTTP_POST, .handler = &wavetable_live_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &wavetable_live_uri);

#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    static const httpd_uri_t ble_get_uri = {
        .uri = "/api/ble", .method = HTTP_GET, .handler = &ble_get_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &ble_get_uri);

    static const httpd_uri_t ble_post_uri = {
        .uri = "/api/ble", .method = HTTP_POST, .handler = &ble_post_handler, .user_ctx = nullptr,
        .is_websocket = false, .handle_ws_control_frames = false, .supported_subprotocol = nullptr};
    httpd_register_uri_handler(server, &ble_post_uri);
#endif

    ESP_LOGI(WEB_API_TAG, "Synth web API routes registered");
}

} // namespace Feature::Synth
