#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <new>

#include "cJSON.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "CvConventions.h"
#include "DeviceSettings.h"
#include "DspPrimitives.h"
#include "EngineStats.h"
#include "Graph.h"
#include "GraphBuilder.h"
#include "LiveParamMsg.h"
#include "KnobActivity.h"
#include "WidgetView.h"
#include "EnvelopeActivity.h"
#include "MasterClock.h"
#include "MemoryDiagnostics.h"
#include "PanelEvents.h"
#include "ParamJournal.hpp"
#include "PresetWriteCache.hpp"
#include "PresetChangedMsg.h"
#include "PresetFill.h"
#include "PresetParser.h"
#include "SynthConfig.h"
#include "UsbMidiEvent.h"

// Owns the render task (pinned to core 1) and the live Graph, plus a second,
// low-priority loader task (core 0) that does the actual JSON-parse +
// GraphBuilder::build for a preset change off the real-time path - see
// loaderTaskLoop(). MIDI events and the loader task's finished Graph* are
// both funneled through queues drained by the render task itself -
// liveGraph_ is therefore only ever touched by that one task, so graph
// swap and MIDI-driven mutation of live node state never race against each
// other or against rendering, with no locks/atomics needed.
class SynthEngine
{
public:
    // `codecHandle` must already be open (Feature::Audio::ES8311::init()).
    // `secondaryI2sTxHandle` is an optional second, already-enabled raw I2S TX
    // channel (Feature::Audio::External::get_tx_handle()) that receives the same
    // audio stream in parallel; pass nullptr if no secondary codec is
    // configured. Unlike the primary sink, this path writes PCM directly via
    // i2s_channel_write() rather than esp_codec_dev (features/audio/external_audio.hpp).
    // `ns4168I2sTxHandle` is the same idea for the NS4168 amp
    // (Feature::Audio::Speaker::get_tx_handle()), fed from the Ns4168Out widget.
    // Any of the three hardware sinks may be absent (nullptr); at least one must
    // be present, since the blocking writes pace the render loop.
    // `presetChangedQueue` and `liveParamQueue` are the same queues
    // Feature::Web's synth API routes were given. `initialPresetPath` is loaded
    // once at startup before the first preset-changed notification (if any)
    // arrives.
    void begin(esp_codec_dev_handle_t codecHandle, i2s_chan_handle_t secondaryI2sTxHandle,
               i2s_chan_handle_t ns4168I2sTxHandle, QueueHandle_t presetChangedQueue, QueueHandle_t liveParamQueue, const char *initialPresetPath,
               i2s_chan_handle_t esI2sTxHandle = nullptr);

    // Enqueues a USB-MIDI event for the render task to apply before its next
    // block. Non-blocking; drops the event if the queue is full rather than
    // stalling the caller (matches the drop-on-backpressure pattern already
    // used by UsbMidiClassDriver's own transfer-complete path). Safe to call
    // from any task.
    bool onMidiEvent(const UsbMidiEvent &event);

    // Audio-core utilization (percent, EMA-smoothed): processing time of a
    // block (queues + renderBlock + PCM conversion, WITHOUT the blocking
    // codec write operation) relative to the real-time budget
    // kBlockSize/kSampleRate. >=100% means the render task needs longer
    // than it is allotted per block (underrun risk). The only writer is the
    // render task itself; std::atomic makes the value safely readable by any
    // reading task (e.g. the periodic WS broadcast in main.cpp), without the
    // render task ever having to block.
    float audioCoreLoadPercent() const { return audioCoreLoadPercent_.load(std::memory_order_relaxed); }

    // Per-widget CPU-load debug display (see Graph::widgetLoadPercent): a
    // snapshot that the render task itself copies out of the
    // (render-task-owned, non-atomic) liveGraph_ after each renderBlock() -
    // see taskLoop(). widgetLoadIds_/widgetLoadPercent_/widgetLoadCount_ are
    // therefore safely readable by any other task (e.g. main.cpp's periodic
    // WS broadcast), without ever touching liveGraph_ itself (which stays
    // strictly render-task-only, see class comment above). idOutSize should
    // be >= sizeof(WidgetSlot::id) (24); idOut is always null-terminated.
    // Returns false (idOut/percentOut unchanged) for i >= widgetLoadCount().
    uint16_t widgetLoadCount() const { return widgetLoadCount_.load(std::memory_order_relaxed); }
    bool widgetLoadAt(uint16_t i, char *idOut, size_t idOutSize, float *percentOut) const
    {
        if (i >= widgetLoadCount_.load(std::memory_order_relaxed) || idOut == nullptr || idOutSize == 0 ||
            percentOut == nullptr)
        {
            return false;
        }
        snprintf(idOut, idOutSize, "%s", widgetLoadIds_[i]);
        *percentOut = widgetLoadPercent_[i].load(std::memory_order_relaxed);
        return true;
    }

    // Edge-summing counterpart to widgetLoadAt() above - same widget index
    // space (0..widgetLoadCount()-1), just the outgoing-edge-summing share of
    // that widget's cost instead of its own render() calls (see
    // Graph::widgetEdgeLoadPercent).
    float widgetEdgeLoadPercentAt(uint16_t i) const
    {
        return i < widgetLoadCount_.load(std::memory_order_relaxed)
                   ? widgetEdgeLoadPercent_[i].load(std::memory_order_relaxed)
                   : 0.0f;
    }

    // CV In/Out "device responding" status AND Digital In/Out "pin configured" status +
    // Digital In's live HIGH/LOW level, for the web UI's missing-device badge and Digital In's
    // on-widget level readout (see synth_web_api.hpp's cvStatus broadcast). Deliberately its
    // OWN scan in taskLoop() below,
    // NOT piggybacked on the widgetLoad* profiler above: that one rotates one widget per
    // block (fine for a slow debug percentage), far too slow for a badge that should appear
    // within a poll cycle or two. A full scan of every widget every block is cheap here (no
    // esp_timer_get_time() calls, just a handful of comparisons/copies at kMaxWidgets=64).
    uint16_t cvStatusCount() const { return cvStatusCount_.load(std::memory_order_relaxed); }
    bool cvStatusAt(uint16_t i, char *idOut, size_t idOutSize, bool *foundOut,
                    bool *isInputOut, float *voltsOut) const
    {
        if (i >= cvStatusCount_.load(std::memory_order_relaxed) || idOut == nullptr || idOutSize == 0 ||
            foundOut == nullptr || isInputOut == nullptr || voltsOut == nullptr)
        {
            return false;
        }
        snprintf(idOut, idOutSize, "%s", cvStatusIds_[i]);
        *foundOut = cvStatusFound_[i].load(std::memory_order_relaxed);
        *isInputOut = cvStatusIsInput_[i].load(std::memory_order_relaxed);
        *voltsOut = cvStatusVolts_[i].load(std::memory_order_relaxed);
        return true;
    }

    // Playback positions of the Sampler widgets' voices for the editor's cursor (web UI
    // "samplerPos" broadcast). Published every block by the render task; a position is a
    // fraction 0..1 of the sample, < 0 for a voice that is not playing.
    static constexpr uint8_t kMaxSamplerStatus = 8;
    static constexpr uint8_t kMaxSamplerStatusVoices = 16;
    uint8_t samplerStatusCount() const { return samplerStatusCount_.load(std::memory_order_relaxed); }
    bool samplerStatusAt(uint8_t i, char *idOut, size_t idOutSize, float *positionsOut, uint8_t *voiceCountOut) const
    {
        if (i >= samplerStatusCount_.load(std::memory_order_relaxed) || idOut == nullptr || idOutSize == 0 ||
            positionsOut == nullptr || voiceCountOut == nullptr)
        {
            return false;
        }
        snprintf(idOut, idOutSize, "%s", samplerStatusIds_[i]);
        const uint8_t voices = samplerStatusVoices_[i].load(std::memory_order_relaxed);
        for (uint8_t v = 0; v < voices; ++v)
            positionsOut[v] = samplerStatusPos_[i][v].load(std::memory_order_relaxed);
        *voiceCountOut = voices;
        return true;
    }

    // P0 baseline diagnostics (documentation/native-synth-optimization-plan-
    // 2026-09-09.md, sections 7/8): the block-level phase breakdown inside
    // Graph::renderBlock (percent of block budget, EMA-smoothed) that the
    // per-widget profiler above can't see, plus the fast-path/instance
    // counters from the most recently completed block. Also logged natively
    // (no browser/JS involved, see taskLoop()) every couple seconds at
    // ESP_LOGI, matching the plan's "native C++ benchmark mode" request.
    struct PhaseSnapshot
    {
        float activityPercent = 0.0f; // voice-activity calc + input buffer clear/fill
        float renderPercent = 0.0f;   // whole renderOrder sweep: node DSP + edge-summing, every widget
        float outputPercent = 0.0f;   // final per-sink output copy
    };
    PhaseSnapshot phaseSnapshot() const
    {
        return {phaseActivityPercent_.load(std::memory_order_relaxed),
                phaseRenderPercent_.load(std::memory_order_relaxed),
                phaseOutputPercent_.load(std::memory_order_relaxed)};
    }
    struct BlockStatsSnapshot
    {
        uint32_t oscPitchConstant = 0;
        uint32_t oscPitchAudioRate = 0;
        uint32_t oscTuneConstant = 0;
        uint32_t oscTuneAudioRate = 0;
        uint32_t oscAmpConstant = 0;
        uint32_t oscAmpAudioRate = 0;
        uint32_t oscSilentSkipped = 0;
        uint32_t oscGainConverged = 0;
        // Mirrors enginestats::BlockCounters' fm* fields - see EngineStats.h.
        uint32_t fmPitchConstant = 0;
        uint32_t fmPitchAudioRate = 0;
        uint32_t fmTuneConstant = 0;
        uint32_t fmTuneAudioRate = 0;
        uint32_t fmAmpConstant = 0;
        uint32_t fmAmpAudioRate = 0;
        uint32_t fmAmpConstantZero = 0;
        uint32_t fmSilentSkipped = 0;
        uint32_t fmGainConverged = 0;
        uint32_t fmModActive = 0;
        uint32_t fmFeedbackActive = 0;
        uint32_t fmSuperSawActive = 0;
        uint32_t dxHolding = 0;
        uint32_t dxRamping = 0;
        uint32_t dxBoundary = 0;
        uint32_t dxShapeConfigured = 0;
        uint32_t instancesTotal = 0;
        uint32_t instancesRendered = 0;
        uint32_t instancesRenderedWhileIdle = 0;
    };
    BlockStatsSnapshot blockStatsSnapshot() const
    {
        BlockStatsSnapshot s;
        s.oscPitchConstant = oscPitchConstant_.load(std::memory_order_relaxed);
        s.oscPitchAudioRate = oscPitchAudioRate_.load(std::memory_order_relaxed);
        s.oscTuneConstant = oscTuneConstant_.load(std::memory_order_relaxed);
        s.oscTuneAudioRate = oscTuneAudioRate_.load(std::memory_order_relaxed);
        s.oscAmpConstant = oscAmpConstant_.load(std::memory_order_relaxed);
        s.oscAmpAudioRate = oscAmpAudioRate_.load(std::memory_order_relaxed);
        s.oscSilentSkipped = oscSilentSkipped_.load(std::memory_order_relaxed);
        s.oscGainConverged = oscGainConverged_.load(std::memory_order_relaxed);
        s.fmPitchConstant = fmPitchConstant_.load(std::memory_order_relaxed);
        s.fmPitchAudioRate = fmPitchAudioRate_.load(std::memory_order_relaxed);
        s.fmTuneConstant = fmTuneConstant_.load(std::memory_order_relaxed);
        s.fmTuneAudioRate = fmTuneAudioRate_.load(std::memory_order_relaxed);
        s.fmAmpConstant = fmAmpConstant_.load(std::memory_order_relaxed);
        s.fmAmpAudioRate = fmAmpAudioRate_.load(std::memory_order_relaxed);
        s.fmAmpConstantZero = fmAmpConstantZero_.load(std::memory_order_relaxed);
        s.fmSilentSkipped = fmSilentSkipped_.load(std::memory_order_relaxed);
        s.fmGainConverged = fmGainConverged_.load(std::memory_order_relaxed);
        s.fmModActive = fmModActive_.load(std::memory_order_relaxed);
        s.fmFeedbackActive = fmFeedbackActive_.load(std::memory_order_relaxed);
        s.fmSuperSawActive = fmSuperSawActive_.load(std::memory_order_relaxed);
        s.dxHolding = dxHolding_.load(std::memory_order_relaxed);
        s.dxRamping = dxRamping_.load(std::memory_order_relaxed);
        s.dxBoundary = dxBoundary_.load(std::memory_order_relaxed);
        s.dxShapeConfigured = dxShapeConfigured_.load(std::memory_order_relaxed);
        s.instancesTotal = instancesTotal_.load(std::memory_order_relaxed);
        s.instancesRendered = instancesRendered_.load(std::memory_order_relaxed);
        s.instancesRenderedWhileIdle = instancesRenderedWhileIdle_.load(std::memory_order_relaxed);
        return s;
    }

    struct TimingSnapshot
    {
        uint32_t sampleCount = 0;
        uint32_t p50Us = 0;
        uint32_t p95Us = 0;
        uint32_t p99Us = 0;
        uint32_t peakUs = 0;
    };
    TimingSnapshot consumeTimingSnapshot();
    uint32_t renderOverrunCount() const { return renderOverrunCount_.load(std::memory_order_relaxed); }
    // Samples hard-limited at +/-1.0 on a raw I2S sink since boot (output overdriven).
    uint32_t clippedSampleCount() const { return clippedSamples_.load(std::memory_order_relaxed); }

    // True when no sink has carried audible output (|sample| > kAudibleThreshold, pre-sink-gain)
    // for at least `ms`. Used to schedule flash writes (features/synth/PresetWriteCache.hpp)
    // into pauses. Also true before the first block ever rendered.
    bool outputSilentFor(uint32_t ms) const
    {
        const int64_t last = lastAudibleUs_.load(std::memory_order_relaxed);
        return esp_timer_get_time() - last >= static_cast<int64_t>(ms) * 1000;
    }
    uint32_t midiDropCount() const { return midiDropCount_.load(std::memory_order_relaxed); }
    uint16_t activeSoundFontVoices() const { return activeSoundFontVoices_.load(std::memory_order_relaxed); }
    bool presetLoadActive() const { return presetLoadActive_.load(std::memory_order_acquire); }
    uint8_t presetLoadProgress() const { return presetLoadProgress_.load(std::memory_order_relaxed); }
    void beginPresetLoad()
    {
        presetLoadProgress_.store(5, std::memory_order_relaxed);
        presetLoadActive_.store(true, std::memory_order_release);
    }
    void cancelPresetLoad() { presetLoadActive_.store(false, std::memory_order_release); }
    struct MidiVoiceUsageSnapshot
    {
        uint16_t active = 0;
        uint16_t maximum = 0;
    };
    MidiVoiceUsageSnapshot midiVoiceUsage() const
    {
        const uint32_t packed = midiVoiceUsagePacked_.load(std::memory_order_acquire);
        return {static_cast<uint16_t>(packed & 0xFFFFu), static_cast<uint16_t>(packed >> 16)};
    }
    // Panel elements (Panel.h). Any task except where noted.
    struct PanelChange // a control moved from the panel, for open browsers
    {
        char widget[24];
        NodeType type;
        uint8_t index;
        float a, b; // Knob: raw. Button: list entry, on. Up/Down: list entry, value. Switches: second one selected
    };
    bool postPanelEvent(const panel::Event &event)
    {
        return panel_.events != nullptr && xQueueSend(panel_.events, &event, 0) == pdTRUE;
    }
    bool takePanelChange(PanelChange &change)
    {
        return panel_.changes != nullptr && xQueueReceive(panel_.changes, &change, 0) == pdTRUE;
    }
    // The page on the display changed. False: the engine has not started yet, try again.
    bool setPanelPage(const panel::Page &page)
    {
        if (panel_.shared == nullptr) return false;
        portENTER_CRITICAL(&panel_.lock);
        panel_.shared->newPage = page;
        portEXIT_CRITICAL(&panel_.lock);
        panel_.pageChanged.store(true, std::memory_order_release);
        return true;
    }
    // Elements that may move the open page's controls, and encoders whose push resets a control; one bit each.
    void setPanelElements(uint16_t turnFree, uint16_t pressFree, uint16_t resets)
    {
        panel_.turnFree.store(turnFree, std::memory_order_relaxed);
        panel_.pressFree.store(pressFree, std::memory_order_relaxed);
        panel_.resets.store(resets, std::memory_order_relaxed);
        panel_.elementsChanged.store(true, std::memory_order_release);
    }
    // Elements the loaded preset uses.
    uint16_t panelTurnBound() const { return panel_.turnBound.load(std::memory_order_relaxed); }
    uint16_t panelPressBound() const { return panel_.pressBound.load(std::memory_order_relaxed); }
    // What the page's controls are assigned to; false when nothing changed since `sequence`.
    bool readPanelAssignment(panel::Assignment &out, uint32_t &sequence)
    {
        const uint32_t now = panel_.sequence.load(std::memory_order_acquire);
        if (now == sequence || panel_.shared == nullptr) return false;
        portENTER_CRITICAL(&panel_.lock);
        out = panel_.shared->assignment;
        portEXIT_CRITICAL(&panel_.lock);
        sequence = now;
        return true;
    }
    // The preset was saved by hand: a push on an encoder goes back to the present values from now on.
    void rememberSavedControls() { panel_.saved.store(true, std::memory_order_release); }

    uint32_t presetChangeSequence() const { return presetChangeSequence_.load(std::memory_order_acquire); }
    // Bumped once per real preset reload (a new/re-saved file, see loaderTaskLoop's `gotMsg`)
    // or Panic - deliberately NOT on a cpuReloadRequested_ overload-watchdog reload, since that
    // one reloads *because of* an overload that may itself be producing real DMA underruns, and
    // resetting right then would erase the evidence. Callers (Feature::Synth::dma_underrun_tick
    // in synth_manager.hpp) poll this to know when to zero the true DMA-underrun counters.
    uint32_t underrunResetSequence() const { return underrunResetSequence_.load(std::memory_order_relaxed); }
    void readCurrentPresetName(char *out, size_t outSize) const
    {
        if (out == nullptr || outSize == 0) return;
        size_t length = 0;
        while (length + 1 < outSize && length + 1 < sizeof(currentPresetName_) &&
               currentPresetName_[length] != '\0')
        {
            ++length;
        }
        memcpy(out, currentPresetName_, length);
        out[length] = '\0';
    }

    struct MidiControlSnapshot
    {
        enum class Kind : uint8_t
        {
            Knob = 0,
            Button = 1,
            UpDownButton = 2,
            Switch = 3,
        };

        uint32_t sequence = 0;
        char widgetLabel[48] = {};
        Kind kind = Kind::Knob;
        uint8_t direction = 0; // UpDownButton: 1=up, 2=down
        uint8_t channel = 0;
        uint8_t cc = 0;
        float raw = 0.0f;
        float value = 0.0f;
    };

    bool readMidiControlSnapshot(MidiControlSnapshot &out) const
    {
        const uint32_t sequence = midiControlSequence_.load(std::memory_order_acquire);
        if (sequence == 0) return false;
        memcpy(out.widgetLabel, midiControlWidgetLabel_, sizeof(out.widgetLabel));
        out.kind = static_cast<MidiControlSnapshot::Kind>(midiControlKind_.load(std::memory_order_relaxed));
        out.direction = midiControlDirection_.load(std::memory_order_relaxed);
        out.channel = midiControlChannel_.load(std::memory_order_relaxed);
        out.cc = midiControlCc_.load(std::memory_order_relaxed);
        out.raw = midiControlRaw_.load(std::memory_order_relaxed);
        out.value = midiControlValue_.load(std::memory_order_relaxed);
        out.sequence = sequence;
        return true;
    }

    bool readMidiCcDebugSnapshot(MidiCcDebugSnapshot &out) const
    {
        return midiCcDebugQueue_ != nullptr && xQueueReceive(midiCcDebugQueue_, &out, 0) == pdTRUE;
    }

    // RMS level in volts of a VU meter widget of the running preset, 0 when there is none.
    float meterLevel(const char *widgetId) const
    {
        const uint32_t hash = meterHash(widgetId);
        for (const auto &meter : meters_)
            if (meter.id.load(std::memory_order_acquire) == hash)
                return sqrtf(meter.meanSquare.load(std::memory_order_relaxed));
        return 0.0f;
    }

    // Display task: the widgets whose content it shows from now on. The slot number of an id is
    // its position here.
    void watchWidgets(const char *const *ids, uint8_t count)
    {
        ViewSlot *slots = viewSlots_.load(std::memory_order_acquire);
        if (slots == nullptr)
        {
            if (count == 0) return;
            void *memory = heap_caps_calloc(WidgetView::kMaxWatched, sizeof(ViewSlot), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (memory == nullptr) return;
            slots = static_cast<ViewSlot *>(memory);
            for (uint8_t i = 0; i < WidgetView::kMaxWatched; ++i) new (&slots[i]) ViewSlot();
            viewSlots_.store(slots, std::memory_order_release);
        }
        for (uint8_t i = 0; i < WidgetView::kMaxWatched; ++i)
            slots[i].id.store(i < count ? widgetViewHash(ids[i]) : 0, std::memory_order_release);
    }

    // Display task: copies the content of a watched widget when it differs from the one
    // `sequence` stands for (0 = none yet).
    bool readWidgetView(uint8_t slot, const char *id, WidgetView &out, uint32_t &sequence) const
    {
        const ViewSlot *slots = viewSlots_.load(std::memory_order_acquire);
        if (slots == nullptr || slot >= WidgetView::kMaxWatched) return false;
        const uint32_t before = slots[slot].sequence.load(std::memory_order_acquire);
        if (before == sequence || (before & 1u) != 0) return false; // unchanged or being written
        out = slots[slot].view;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slots[slot].sequence.load(std::memory_order_relaxed) != before || out.id != widgetViewHash(id)) return false;
        sequence = before;
        return true;
    }

    uint32_t takeControlDebugDropped() { return controlDebugDropped_.exchange(0, std::memory_order_relaxed); }

    // Render-task diagnostics, printed by Feature::Synth::log_render_diagnostics_tick() on
    // app_main's task. The render task must never call ESP_LOG itself: stdout is one locked
    // stream, so it would wait behind other tasks' console lines (~7 ms each at 115200 baud)
    // and could stall longer than the I2S DMA ring lasts.
    template <typename T>
    struct DiagReport
    {
        std::atomic<uint32_t> seq{0};
        T data{};
        void publish(const T &value) // single writer: the render task
        {
            seq.fetch_add(1, std::memory_order_acq_rel); // odd: write in progress
            data = value;
            seq.fetch_add(1, std::memory_order_release);
        }
        bool take(T &out, uint32_t &lastSeq) const // diagnostics only - a torn read is skipped
        {
            const uint32_t s = seq.load(std::memory_order_acquire);
            if ((s & 1u) != 0 || s == lastSeq) return false;
            out = data;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) != s) return false;
            lastSeq = s;
            return true;
        }
    };
    struct OverrunReport
    {
        uint32_t processUs, budgetUs, presetUs, midiEvents, midiUs, liveParams, liveParamUs, renderUs,
            postRenderUs, esConvertUs, wmConvertUs, nsConvertUs;
    };
    struct StallReport
    {
        uint32_t totalUs, processUs, esWriteUs, wmWriteUs, nsWriteUs;
    };
    struct DiscontinuityReport
    {
        const char *sink;
        int32_t maxStep;
    };
    DiagReport<OverrunReport> overrunReport;
    DiagReport<StallReport> stallReport;
    DiagReport<DiscontinuityReport> discontinuityReport;

    // sink: 0 = LVGL display, 1 = SSD1306 OLED; each display drains its own queue.
    bool readKnobActivity(KnobActivity &out, int sink = 0) const
    {
        return knobActivityQueues_[sink] != nullptr && xQueueReceive(knobActivityQueues_[sink], &out, 0) == pdTRUE;
    }

    // Set whenever a build (see buildFromFile) had to use fewer voices than
    // requested - either because the requested count wouldn't fit in
    // internal RAM alone (see GraphBuilder::build's retry-with-fewer-voices
    // comment; voicesCapReason() 0), or because the render task detected the
    // *previous* voice count sustainably exceeding the real-time budget and
    // asked for one fewer (see taskLoop's overload watchdog; reason 1).
    // voicesCapEventId() increments on every such occurrence (including
    // repeats of the same requested/effective pair) so a poller (main.cpp's
    // loop()) can tell "there's a new one to report" apart from "still the
    // same one already broadcast" - a plain latest-value pair alone can't
    // distinguish those two cases.
    uint32_t voicesCapEventId() const { return voicesCapEventId_.load(std::memory_order_relaxed); }
    uint16_t voicesCapRequested() const { return voicesCapRequested_.load(std::memory_order_relaxed); }
    uint16_t voicesCapEffective() const { return voicesCapEffective_.load(std::memory_order_relaxed); }
    uint8_t voicesCapReason() const { return voicesCapReason_.load(std::memory_order_relaxed); }

    // Silences every output (smoothed like a volume change), for a firmware update.
    void setOutputMuted(bool muted) { outputMuted_.store(muted, std::memory_order_relaxed); }

    void requestPanic()
    {
        panicClearMidiRequested_.store(true, std::memory_order_relaxed);
        panicReloadRequested_.store(true, std::memory_order_relaxed);
        synth::transport().requestRun(false);
        if (synth::gMidiSend != nullptr) synth::gMidiSend(0, 0, 1, 0, synth::sampleTimeUs(0));
    }

    // Incoming MIDI clock, start, continue or stop with its arrival time. From any task.
    void postClock(uint8_t status, int64_t us)
    {
        const ClockMessage message{us, status};
        if (clockQueue_ != nullptr) xQueueSend(clockQueue_, &message, 0);
    }

    // Optional USB-audio tap: submitOut() hands the produced block over as
    // interleaved stereo PCM (device->host), mixHostIn() mixes received host
    // audio (host->device) into the codec block. Both as plain function
    // pointers, to avoid coupling the audio engine to the USB layer. main.cpp
    // sets these to UsbAudioDevice calls.
    using TapSubmit = void (*)(const int16_t *interleaved, size_t samples);
    using TapMix = void (*)(float *blockL, float *blockR, size_t frames);
    void setUsbAudioTap(TapSubmit submitOut, TapMix mixHostIn)
    {
        submitOut_ = submitOut;
        mixHostIn_ = mixHostIn;
    }

    // Optional microphone source for the Mic-In widget: called once per block on the render
    // task, must fill `frames` mono samples (+/-1.0) without blocking (zeros if no data yet).
    // Plain function pointer, same reasoning as TapSubmit/TapMix above.
    using MicRead = void (*)(float *block, size_t frames);
    void setMicInput(MicRead read) { micRead_ = read; }

    // Optional stereo ADC source for the External I2S-In widget: same contract as MicRead, but fills
    // `frames` samples into each of `left` and `right`.
    using StereoRead = void (*)(float *left, float *right, size_t frames);
    void setWm8960Input(StereoRead read) { wm8960Read_ = read; }

    // Optional MIDI-CC-out sink: fires whenever a MIDI-learned Knob's value
    // changes so a controller with LED rings/motorized faders can mirror it
    // back (e.g. a preset loaded with different values than the hardware is
    // currently showing). Same "plain function pointer" reasoning as
    // TapSubmit/TapMix above - synth_manager.hpp sets this to a wrapper that
    // reaches into the USB-host/BLE MIDI transports, the engine itself stays
    // unaware of which transport(s) are even active.
    using MidiCcOut = void (*)(uint8_t channel, uint8_t cc, uint8_t value7bit);
    void setMidiCcOutCallback(MidiCcOut cb) { midiCcOut_ = cb; }
    using MidiFeedbackOut = bool (*)(uint8_t, uint8_t, uint8_t);
    using MidiConnectionGeneration = uint32_t (*)();
    void setMidiFeedbackCallbacks(MidiFeedbackOut out, MidiConnectionGeneration generation)
    {
        midiFeedbackOut_ = out;
        midiConnectionGeneration_ = generation;
    }
    MidiCcOut midiCcOutCallback() const { return midiCcOut_; }

    // Public entry point for a live (browser-driven) Knob change to also
    // light up the on-device activity overlay - the same one a real
    // incoming MIDI CC message already lights up (see
    // publishMidiControlActivity, private below). Called from
    // applyLiveParamMessage with the KnobLiveChangeInfo Graph::
    // applyLiveParams reports back.
    void publishKnobActivityFromUi(const char *label, uint8_t channel, uint8_t cc, uint8_t raw, float value)
    {
        publishMidiControlSnapshot(label, MidiControlSnapshot::Kind::Knob, 0, channel, cc, raw, value);
    }

    bool publishEnvelopeActivity(const char *widgetId, const char *parameter)
    {
        if (liveGraph_ == nullptr || !hasKnobActivitySink()) return false;
        for (uint16_t w = 0; w < liveGraph_->widgetCount; ++w)
        {
            const auto &widget = liveGraph_->widgets[w];
            if (strcmp(widget.id, widgetId) != 0 ||
                !isEnvelopeShapeParameter(widget.type, parameter)) continue;
            KnobActivity activity{};
            activity.updatedUs = esp_timer_get_time();
            activity.presetSequence = presetChangeSequence();
            snprintf(activity.sourceId, sizeof(activity.sourceId), "%s", widget.id);
            snprintf(activity.name, sizeof(activity.name), "%s", widget.label[0] ? widget.label : widget.id);
            fillEnvelopeActivity(activity, liveGraph_->instances[widget.instanceBase]);
            pushKnobActivity(activity);
            return true;
        }
        return false;
    }

    // Per-sink output routing. The master stream (graph's AudioOut) is
    // weighted per output target (USB-mic-IN, ES8311, WM8960, NS4168) individually
    // via gain/mute. Only read/written on the render task (ws "paramUpdate"
    // is wired there) - hence no locks needed.
    struct SinkParams
    {
        float gain = 1.0f;
        bool muted = false;
    };
    // index: 0=USB, 1=ES8311, 2=add-on audio chip, 3=onboard speaker amp
    const SinkParams &sink(size_t index) const { return sink_[index]; }

    // Applies an already-parsed reserved "@out:*" paramUpdate to a hardware
    // output sink. Only ever called on the render task.
    bool applyOutputParam(const char *widgetId, cJSON *params);

    // Live wavetable edit (POST /api/wavetable, see synth_web_api.hpp): hands
    // a freshly parsed bank for one Wavetable widget to the render task, which
    // swaps it into every voice instance at the next block - no graph
    // rebuild, so drawing in the editor is heard immediately. Takes over the
    // caller's reference to `bank` in every case (released here when the
    // queue is full). Safe to call from any task.
    bool postLiveWavetable(const char *widgetId, wavetable::Bank *bank)
    {
        if (liveWavetableQueue_ == nullptr || widgetId == nullptr || bank == nullptr)
        {
            wavetable::release(bank);
            return false;
        }
        LiveWavetableMsg msg{};
        snprintf(msg.widgetId, sizeof(msg.widgetId), "%s", widgetId);
        msg.bank = bank;
        if (xQueueSend(liveWavetableQueue_, &msg, 0) != pdTRUE)
        {
            wavetable::release(bank);
            return false;
        }
        return true;
    }

private:
    struct LiveWavetableMsg
    {
        char widgetId[24];
        wavetable::Bank *bank;
    };

    // Render task: drains LiveWavetableMsg and swaps the banks in (or just
    // drops them when `graph` is null - graph swap/reset path).
    void applyLiveWavetables(Graph *graph)
    {
        LiveWavetableMsg msg;
        while (liveWavetableQueue_ != nullptr && xQueueReceive(liveWavetableQueue_, &msg, 0) == pdTRUE)
        {
            if (graph != nullptr)
            {
                for (uint16_t w = 0; w < graph->widgetCount; ++w)
                {
                    const WidgetSlot &slot = graph->widgets[w];
                    if ((slot.type != NodeType::Wavetable && slot.type != NodeType::FmOscillator &&
                         slot.type != NodeType::Lfo) ||
                        strcmp(slot.id, msg.widgetId) != 0)
                        continue;
                    for (uint16_t v = 0; v < slot.instanceCount; ++v)
                    {
                        NodeInstance &inst = graph->instances[slot.instanceBase + v];
                        wavetable::Bank *&target =
                            slot.type == NodeType::FmOscillator ? inst.fmOsc.wavetableBank : inst.lfo.wavetableBank;
                        wavetable::Bank *old = target;
                        target = wavetable::acquire(msg.bank);
                        // Last reference to a replaced bank frees ~8KB of
                        // PSRAM right here on the render task - a single
                        // heap_caps_free(), and only at editor-stroke rate.
                        wavetable::release(old);
                    }
                    break;
                }
            }
            wavetable::release(msg.bank);
        }
    }

    void publishMidiVoiceUsage()
    {
        uint16_t active = 0;
        uint16_t maximum = 0;
        if (liveGraph_ != nullptr)
        {
            liveGraph_->midiVoiceUsage(active, maximum);
        }
        midiVoiceUsagePacked_.store((static_cast<uint32_t>(maximum) << 16) | active,
                                    std::memory_order_release);
    }

    // Mirrors every MIDI-learned Knob's current value back out to a
    // connected controller (see setMidiCcOutCallback) - called once right
    // after a preset finishes loading, so a controller with LED rings/
    // motorized faders shows what the just-loaded preset actually set,
    // not whatever position it was left at before the reload.
    void resetMidiControlFeedback()
    {
        // A fresh graph's per-control feedback stamps start invalid. Send in
        // bounded batches from the regular render loop, not in the preset swap.
        midiFeedbackWidget_ = 0;
        if (liveGraph_ != nullptr && liveGraph_->presetBpm >= 0.0f)
            synth::masterClock().bpm = liveGraph_->presetBpm;
        if (liveGraph_ != nullptr)
            synth::controlStride() = liveGraph_->presetControlStride;
        synth::masterClock().midiFeedback = UINT32_MAX;
    }

    void synchronizeMidiControls()
    {
        if (midiFeedbackOut_ == nullptr || liveGraph_ == nullptr) return;
        const uint32_t generation = midiConnectionGeneration_ ? midiConnectionGeneration_() : 0;
        if (generation != midiFeedbackGeneration_) {
            midiFeedbackGeneration_ = generation;
            synth::masterClock().midiFeedback = UINT32_MAX;
            for (uint16_t w = 0; w < liveGraph_->widgetCount; ++w) {
                auto &inst = liveGraph_->instances[liveGraph_->widgets[w].instanceBase];
                if (inst.type == NodeType::Knob) inst.knob->feedbackLayer = UINT8_MAX;
                if (inst.type == NodeType::Button) inst.button->feedbackLayer = UINT8_MAX;
            }
        }
        unsigned sent = 0;
        auto &clock = synth::masterClock();
        const int tempoRaw = clock.feedbackValue();
        if (tempoRaw >= 0) {
            const uint32_t stamp = (static_cast<uint32_t>(clock.midiChannel) << 16) |
                                  (static_cast<uint32_t>(clock.midiCc) << 8) | tempoRaw;
            if (clock.midiFeedback != stamp) {
                if (!midiFeedbackOut_(clock.midiChannel, clock.midiCc, tempoRaw)) return;
                clock.midiFeedback = stamp;
                ++sent;
            }
        }
        auto send = [&](auto &control, uint8_t raw) {
            if (control.cc < 0 || control.cc > 127 || control.channel < 0 || control.channel > 15) return true;
            const uint32_t stamp = (static_cast<uint32_t>(control.channel) << 16) |
                                   (static_cast<uint32_t>(control.cc) << 8) | raw;
            if (stamp == control.midiFeedback) return true;
            if (!midiFeedbackOut_(control.channel, control.cc, raw)) return false;
            control.midiFeedback = stamp;
            ++sent;
            return true;
        };
        for (uint16_t checked = 0; checked < liveGraph_->widgetCount; ++checked) {
            if (midiFeedbackWidget_ >= liveGraph_->widgetCount) midiFeedbackWidget_ = 0;
            auto &inst = liveGraph_->instances[liveGraph_->widgets[midiFeedbackWidget_].instanceBase];
            auto synchronize = [&](auto &state, auto value) {
                if (state.feedbackLayer != state.activeLayer) {
                    state.feedbackLayer = state.activeLayer;
                    for (uint8_t i = 0; i < state.count; ++i)
                        state.controls[state.controlIndex(i, state.activeLayer)].midiFeedback = UINT32_MAX;
                }
                for (uint8_t i = 0; i < state.count; ++i) {
                    auto &control = state.controls[state.controlIndex(i, state.activeLayer)];
                    const int raw = value(control);
                    if (raw >= 0 && !send(control, static_cast<uint8_t>(raw))) return false;
                    if (sent >= 4) return false;
                }
                return true;
            };
            bool done = true;
            if (inst.type == NodeType::Knob)
                done = synchronize(*inst.knob, [](const KnobControl &control) {
                    if (!std::isfinite(control.raw)) return -1;
                    return static_cast<int>(std::fmax(0.0f, std::fmin(127.0f, control.raw)) + 0.5f);
                });
            else if (inst.type == NodeType::Button)
                done = synchronize(*inst.button, [](const ButtonControl &control) {
                    if (control.midiType != nodes::button::kButtonMidiCc) return -1;
                    return static_cast<int>(control.feedbackValue());
                });
            if (!done) return; // Queue full or batch budget reached; retry next block.
            ++midiFeedbackWidget_;
        }
    }

    void setCurrentPresetNameFromPath(const char *path)
    {
        currentPresetName_[0] = '\0';
        if (path == nullptr || strcmp(path, presetpaths::unnamedPath()) == 0) return;
        const char *base = strrchr(path, '/');
        base = base != nullptr ? base + 1 : path;
        size_t length = strlen(base);
        if (length >= 5 && strcmp(base + length - 5, ".json") == 0) length -= 5;
        if (length >= sizeof(currentPresetName_)) length = sizeof(currentPresetName_) - 1;
        memcpy(currentPresetName_, base, length);
        currentPresetName_[length] = '\0';
    }

    void publishMidiControlActivity(const UsbMidiEvent &event)
    {
        if (liveGraph_ == nullptr || event.codeIndex != 0xB) return;
        const uint8_t channel = event.status & 0x0F;
        for (uint16_t w = 0; w < liveGraph_->widgetCount; ++w)
        {
            const WidgetSlot &widget = liveGraph_->widgets[w];
            NodeInstance &instance = liveGraph_->instances[widget.instanceBase];
            const char *label = widget.label[0] != '\0' ? widget.label : widget.id;

            if (widget.type == NodeType::Knob && instance.knob != nullptr)
            {
                // A Knob widget can bundle several physical controls (see
                // KnobNode.h's count/controls[]) - check every control's
                // (cc, channel) pair, not just the first, or turning any
                // pot but the first would never light up the activity panel.
                for (uint8_t controlIndex = 0; controlIndex < instance.knob->count; ++controlIndex)
                {
                    const KnobControl &binding = instance.knob->controls[controlIndex];
                    if (binding.cc >= 0 && static_cast<uint8_t>(binding.cc) == event.data1 &&
                        binding.channel >= 0 && static_cast<uint8_t>(binding.channel) == channel)
                    {
                        const KnobControl &control = instance.knob->controls[
                            KnobState::controlIndex(controlIndex, instance.knob->activeLayer)];
                        publishMidiControlSnapshot(label, MidiControlSnapshot::Kind::Knob, controlIndex, channel,
                                                   event.data1, event.data2, control.currentValue);
                        break;
                    }
                }
            }
            else if (widget.type == NodeType::Button && instance.button != nullptr)
            {
                for (uint8_t buttonIndex = 0; buttonIndex < instance.button->count; ++buttonIndex)
                {
                    const ButtonControl &binding = instance.button->controls[buttonIndex];
                    if (binding.midiType != nodes::button::kButtonMidiCc ||
                        binding.cc < 0 || static_cast<uint8_t>(binding.cc) != event.data1 ||
                        binding.channel < 0 || static_cast<uint8_t>(binding.channel) != channel)
                        continue;
                    const ButtonControl &control = instance.button->controls[
                        ButtonState::controlIndex(buttonIndex, instance.button->activeLayer)];
                    publishMidiControlSnapshot(label, MidiControlSnapshot::Kind::Button, buttonIndex, channel,
                                               event.data1, event.data2, control.currentValue);
                    break;
                }
            }
            else if (widget.type == NodeType::UpDownButton && instance.upDownButton != nullptr)
            {
                auto &upDown = *instance.upDownButton;
                const bool matchedUp = upDown.ccUp >= 0 && static_cast<uint8_t>(upDown.ccUp) == event.data1 &&
                                       upDown.channelUp >= 0 && static_cast<uint8_t>(upDown.channelUp) == channel;
                const bool matchedDown = upDown.ccDown >= 0 && static_cast<uint8_t>(upDown.ccDown) == event.data1 &&
                                         upDown.channelDown >= 0 && static_cast<uint8_t>(upDown.channelDown) == channel;
                if (matchedUp)
                {
                    publishMidiControlSnapshot(label, MidiControlSnapshot::Kind::UpDownButton, 1, channel,
                                               event.data1, event.data2, upDown.currentOutput());
                }
                if (matchedDown)
                {
                    publishMidiControlSnapshot(label, MidiControlSnapshot::Kind::UpDownButton, 2, channel,
                                               event.data1, event.data2, upDown.currentOutput());
                }
            }
            else if (widget.type == NodeType::Switch &&
                     instance.switchState.cc >= 0 && static_cast<uint8_t>(instance.switchState.cc) == event.data1 &&
                     instance.switchState.channel >= 0 && static_cast<uint8_t>(instance.switchState.channel) == channel)
            {
                publishMidiControlSnapshot(label, MidiControlSnapshot::Kind::Switch, 0, channel,
                                           event.data1, event.data2, instance.switchState.selectIn2 ? 1.0f : 0.0f);
            }
        }
    }

    void publishMidiControlSnapshot(const char *label, MidiControlSnapshot::Kind kind, uint8_t direction,
                                    uint8_t channel, uint8_t cc, uint8_t raw, float value)
    {
        snprintf(midiControlWidgetLabel_, sizeof(midiControlWidgetLabel_), "%s", label != nullptr ? label : "");
        midiControlKind_.store(static_cast<uint8_t>(kind), std::memory_order_relaxed);
        midiControlDirection_.store(direction, std::memory_order_relaxed);
        midiControlChannel_.store(channel, std::memory_order_relaxed);
        midiControlCc_.store(cc, std::memory_order_relaxed);
        midiControlRaw_.store(static_cast<float>(raw), std::memory_order_relaxed);
        midiControlValue_.store(value, std::memory_order_relaxed);
        midiControlSequence_.fetch_add(1, std::memory_order_release);
    }

    void publishMidiCcDebugSnapshot(const MidiCcDebugSnapshot &snapshot)
    {
        if (midiCcDebugQueue_ == nullptr || xQueueSend(midiCcDebugQueue_, &snapshot, 0) != pdTRUE)
        {
            // Diagnostic backpressure must retain the newest value, not replay an old turn.
            MidiCcDebugSnapshot discarded{};
            if (midiCcDebugQueue_ != nullptr)
                xQueueReceive(midiCcDebugQueue_, &discarded, 0);
            if (!discarded.isKnob)
                controlDebugDropped_.fetch_add(1, std::memory_order_relaxed);
            if (midiCcDebugQueue_ != nullptr)
                xQueueSend(midiCcDebugQueue_, &snapshot, 0);
        }
        if (!(snapshot.isKnob || snapshot.isButton) || !hasKnobActivitySink()) return;
        KnobActivity activity{};
        activity.updatedUs = esp_timer_get_time();
        activity.presetSequence = presetChangeSequence();
        activity.controlIndex = snapshot.controlIndex;
        activity.raw = snapshot.rawValue;
        activity.isButton = snapshot.isButton;
        activity.on = snapshot.buttonOn;
        activity.listIndex = snapshot.buttonListIndex;
        activity.sourceValue = snapshot.sourceValue;
        memcpy(activity.sourceId, snapshot.sourceId, sizeof(activity.sourceId));
        memcpy(activity.name, snapshot.knobName, sizeof(activity.name));
        const uint8_t count = snapshot.targetCount > 0 ? snapshot.targetCount : 1;
        for (uint8_t i = 0; i < count; ++i)
        {
            if (snapshot.targetCount > 0)
            {
                const auto &target = snapshot.targets[i];
                memcpy(activity.targetId, target.targetId, sizeof(activity.targetId));
                memcpy(activity.device, target.targetLabel, sizeof(activity.device));
                memcpy(activity.port, target.paramName, sizeof(activity.port));
                activity.targetType = static_cast<uint8_t>(target.targetType);
                activity.targetValue = target.value;
                activity.targetValueRaw = target.raw;
                publishEnvelopeActivity(target.targetId, target.paramName);
            }
            pushKnobActivity(activity);
        }
    }

    bool hasKnobActivitySink() const { return knobActivityQueues_[0] != nullptr || knobActivityQueues_[1] != nullptr; }

    // Drop the oldest entry when a display falls behind; the latest state matters most.
    void pushKnobActivity(const KnobActivity &activity)
    {
        for (QueueHandle_t queue : knobActivityQueues_)
        {
            if (queue == nullptr || xQueueSend(queue, &activity, 0) == pdTRUE) continue;
            KnobActivity discarded{};
            xQueueReceive(queue, &discarded, 0);
            xQueueSend(queue, &activity, 0);
        }
    }

    static void taskEntry(void *arg);
    void taskLoop();
    // voiceCeiling caps the voice count regardless of what the preset's
    // MidiIn widget(s) request - default SYNTH_VOICE_COUNT means "no
    // additional restriction beyond the preset itself and GraphBuilder's own
    // internal-RAM-fit retry". Only the overload-watchdog reload path (see
    // taskLoop/loaderTaskLoop) passes a tighter one.
    // allowPreFree: whether this rebuild may ask the render task to free
    // liveGraph_ first (see preFreeRequested_ comment). Must be
    // false for taskLoop()'s own initial boot call - that call runs
    // synchronously ON the render task itself, before its while(true) loop
    // (the only place that services preFreeRequested_) has even started, so
    // the request could never be answered. Harmless either way at boot
    // anyway: liveGraph_ there is already just the trivial Graph::allocate()
    // placeholder, so there is no old-graph RAM to free.
    Graph *buildFromFile(const char *path, uint16_t voiceCeiling = SYNTH_VOICE_COUNT, bool allowPreFree = true,
                         bool forcePreFree = false);

    // JSON parse + GraphBuilder::build can "easily take tens of ms" (see the
    // overrun log comment below) - far above the ~2.7ms block budget at
    // 128/48000. If that ran in the render task, even a muted block would
    // arrive far too late at the codec and let its DMA ring run dry - a
    // click that depends purely on timing and is NOT fixed by the loudness
    // fade alone. Hence a separate, low-priority task (on core 0, never core
    // 1) parses/builds the new graph; the render task only receives the
    // finished Graph* (cheap pointer swap) via builtGraphQueue_.
    static void loaderTaskEntry(void *arg);
    void loaderTaskLoop();

    struct BuiltGraphMsg
    {
        Graph *graph = nullptr;
        char path[300] = {};
    };

    esp_codec_dev_handle_t codecHandle_ = nullptr;
    i2s_chan_handle_t secondaryI2sTxHandle_ = nullptr;
    i2s_chan_handle_t ns4168I2sTxHandle_ = nullptr;
    // The codec managers leave their TX channels disabled when the synth is built in; each is
    // enabled right before the first block written to it (the DMA then never runs dry before the
    // engine has started, which used to count 40-80 harmless "underruns" at every boot).
    i2s_chan_handle_t esI2sTxHandle_ = nullptr;
    QueueHandle_t presetChangedQueue_ = nullptr;
    QueueHandle_t liveParamQueue_ = nullptr;
    QueueHandle_t liveWavetableQueue_ = nullptr; // any task -> render task, LiveWavetableMsg (see postLiveWavetable)
    QueueHandle_t midiEventQueue_ = nullptr;
    struct PanelShared // in PSRAM
    {
        panel::Page page, newPage;
        panel::Assignment assignment, nextAssignment;
    };
    struct PanelState
    {
        QueueHandle_t events = nullptr, changes = nullptr;
        PanelShared *shared = nullptr;
        portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
        const Graph *graph = nullptr; // the one turnBound etc. belong to
        std::atomic<bool> pageChanged{false}, elementsChanged{false}, saved{false};
        std::atomic<uint16_t> turnFree{0}, pressFree{0}, resets{0}, turnBound{0}, pressBound{0};
        std::atomic<uint32_t> sequence{0};
    } panel_;
    void handlePanel();
    struct ClockMessage { int64_t us; uint8_t status; };
    QueueHandle_t clockQueue_ = nullptr;

    // Moves the transport on by one block and hands its clock messages to the MIDI outputs.
    void advanceTransport(int64_t nowUs)
    {
        auto &transport = synth::transport();
        const auto &mc = synth::masterClock();
        transport.beginBlock(nowUs, synth::kBlockSize, synth::gExternalClock.load(std::memory_order_relaxed),
                             mc.roundBpm ? roundf(mc.bpm) : mc.bpm);
        ClockMessage message;
        while (clockQueue_ != nullptr && xQueueReceive(clockQueue_, &message, 0) == pdTRUE)
            transport.clockIn(message.status, message.us);
        transport.finishBlock();
        if (synth::gMidiSend == nullptr) return;
        for (size_t i = 0; i < transport.outputCount(); ++i)
        {
            const auto &out = transport.outputs()[i];
            synth::gMidiSend(synth::kAllMidiPorts, out.status, 0, 0, synth::sampleTimeUs(out.sample));
        }
    }
    QueueHandle_t builtGraphQueue_ = nullptr; // length 1; loader task -> render task, fully-built Graph* ready to swap in
    QueueHandle_t retiredGraphQueue_ = nullptr; // render task -> loader task; heap destruction stays off the real-time core
    TaskHandle_t taskHandle_ = nullptr;
    TaskHandle_t loaderTaskHandle_ = nullptr;
    char currentPresetPath_[300] = {}; // matches PresetChangedMsg::path - see its comment for the sizing rationale; render-task-owned (only ever written at swap time in taskLoop), see loaderKnownPresetPath_ below for the loader task's own copy
    char currentPresetName_[presetpaths::kMaxNameLen] = {};
    char loaderKnownPresetPath_[300] = {}; // loader-task-owned twin of currentPresetPath_ - same initial value (set once in begin(), before either task runs), kept in sync independently within loaderTaskLoop as it processes each PresetChangedMsg. Exists solely so the overload-watchdog reload (see taskLoop) has a path to rebuild from without the loader task reading currentPresetPath_ across tasks (a plain char[300], not atomic - the render task can be mid-write to it right as a reload starts)

    // Written by the render task only, read by the display: no access to the graph itself.
    struct Meter
    {
        std::atomic<uint32_t> id{0}; // meterHash() of the widget id, 0 = unused
        std::atomic<float> meanSquare{0.0f};
    };
    Meter meters_[Graph::kMaxMeters];
    uint8_t meterBlock_ = 0;

    static uint32_t meterHash(const char *id) { return widgetViewHash(id); }

    // Widgets shown by the display, see WidgetView.h. The display sets `id`, the rest belongs to
    // the render task; `sequence` is odd while `view` is being written.
    struct ViewSlot
    {
        std::atomic<uint32_t> id{0};
        std::atomic<uint32_t> sequence{0};
        uint32_t foundId = 0;
        uint16_t foundTag = 0;
        const Graph *foundIn = nullptr;
        int32_t widget = -1;
        WidgetView view{};
    };
    std::atomic<ViewSlot *> viewSlots_{nullptr}; // PSRAM, allocated with the first watched widget
    WidgetView viewScratch_{};
    uint8_t viewCursor_ = 0;

    void publishWidgetView() // at most one per block
    {
        ViewSlot *slots = viewSlots_.load(std::memory_order_acquire);
        if (slots == nullptr) return;
        uint32_t id = 0;
        for (uint8_t i = 0; i < WidgetView::kMaxWatched && id == 0; ++i)
        {
            viewCursor_ = (viewCursor_ + 1) % WidgetView::kMaxWatched;
            id = slots[viewCursor_].id.load(std::memory_order_acquire);
        }
        if (id == 0) return;
        ViewSlot &slot = slots[viewCursor_];
        if (slot.foundId != id || slot.foundIn != liveGraph_ || slot.foundTag != liveGraph_->journalTag)
        {
            slot.foundId = id;
            slot.foundIn = liveGraph_;
            slot.foundTag = liveGraph_->journalTag;
            slot.widget = -1;
            for (uint16_t w = 0; w < liveGraph_->widgetCount && slot.widget < 0; ++w)
            {
                const WidgetSlot &widget = liveGraph_->widgets[w];
                if ((widget.type == NodeType::Adsr || widget.type == NodeType::DxEnvelope ||
                     widget.type == NodeType::DrumSequencer || widget.type == NodeType::StepArpeggiator) &&
                    widgetViewHash(widget.id) == id)
                    slot.widget = w;
            }
        }
        if (slot.widget < 0) return;
        memset(&viewScratch_, 0, sizeof(viewScratch_));
        viewScratch_.id = id;
        const WidgetSlot &widget = liveGraph_->widgets[slot.widget];
        fillWidgetView(viewScratch_, &liveGraph_->instances[widget.instanceBase], widget.instanceCount);
        if (memcmp(&viewScratch_, &slot.view, sizeof(viewScratch_)) == 0) return;
        const uint32_t sequence = slot.sequence.load(std::memory_order_relaxed);
        slot.sequence.store(sequence + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        memcpy(&slot.view, &viewScratch_, sizeof(viewScratch_));
        slot.sequence.store(sequence + 2, std::memory_order_release);
    }

    void publishMeterLevels() // every 8th block (~20 ms)
    {
        if ((++meterBlock_ & 7u) != 0) return;
        for (uint8_t i = 0; i < Graph::kMaxMeters; ++i)
        {
            uint32_t id = 0;
            if (i < liveGraph_->meterCount)
            {
                const WidgetSlot &slot = liveGraph_->widgets[liveGraph_->meterWidgets[i]];
                id = meterHash(slot.id);
                meters_[i].meanSquare.store(liveGraph_->instances[slot.instanceBase].meter.meanSquare,
                                            std::memory_order_relaxed);
            }
            meters_[i].id.store(id, std::memory_order_release);
        }
    }

    Graph *liveGraph_ = nullptr; // owned by, and only ever accessed on, the render task

    TapSubmit submitOut_ = nullptr;
    TapMix mixHostIn_ = nullptr;
    MicRead micRead_ = nullptr;
    StereoRead wm8960Read_ = nullptr;
    MidiCcOut midiCcOut_ = nullptr;
    MidiFeedbackOut midiFeedbackOut_ = nullptr;
    MidiConnectionGeneration midiConnectionGeneration_ = nullptr;
    uint32_t midiFeedbackGeneration_ = 0;
    uint16_t midiFeedbackWidget_ = 0;

    SinkParams sink_[4];

    // Master-output fade, multiplied across ALL sinks over a preset reload
    // (in addition to their own gain), to avoid the click that a hard graph
    // swap would otherwise cause: instead of fading the new graph in at full
    // loudness, first fade to silence, then swap the graph, then fade back in.
    enum class OutputFadeState : uint8_t
    {
        Idle,
        FadingOut,
        FadingIn,
    };
    OutputFadeState outputFadeState_ = OutputFadeState::Idle;
    float outputFadeMul_ = 1.0f; // currently effective multiplier, ramped sample-accurately
    float masterVolumeMul_ = 1.0f; // smoothed synth::deviceSettings().volume (squared taper)
    Graph *pendingGraph_ = nullptr; // fully built by the loader task, waits for the swap after fade-out
    char pendingPresetPath_[300] = {}; // path of pendingGraph_, for currentPresetPath_ after the swap

    // Pre-free handshake (see buildFromFile()): a rebuild briefly needs room
    // for OLD+NEW simultaneously (the old graph still renders while the
    // loader task builds the new one) - more internal RAM peak than boot ever
    // needed (there the "old" graph is only an empty placeholder).
    // preFreeRequested_ is the loader task's request to the
    // render task to free liveGraph_ NOW (via fade-out, then placeholder),
    // BEFORE building at all; preFreeDone_ is the confirmation back.
    // preFreeInFlight_ is a pure render-task-owned state flag (no atomic
    // needed, like liveGraph_ itself) and distinguishes in the fade-swap code
    // block "this fade-out is a pre-free" from "this fade-out is a normal
    // pendingGraph_ swap". Same relaxed-atomic pattern as cpuReloadRequested_/
    // cpuReloadPending_ below - no new sync style.
    bool preFreeInFlight_ = false;
    std::atomic<bool> preFreeRequested_{false};
    std::atomic<bool> preFreeDone_{false};

    // Overload-Watchdog (render task only, taskLoop): tracks how long
    // audioCoreLoadPercent_ has been continuously above kSynthEngineOverloadPercentThreshold
    // (see SynthEngine.cpp) - 0 means "not currently in a streak". A single
    // spike (a preset reload, a MIDI chord burst, a flurry of live-param
    // updates - see the Audio-Overrun log comment) decays out of the EMA
    // within its ~53ms time constant and never reaches the sustained
    // threshold; only a graph that's genuinely too heavy stays elevated long
    // enough to trigger a reduced-voice reload.
    int64_t overloadStartUs_ = 0;

    std::atomic<float> audioCoreLoadPercent_{0.0f};

    // Per-widget CPU-load snapshot (see widgetLoadAt() above) - IDs are pure
    // char arrays (only overwritten by the render task, very rarely on a
    // preset reload; a torn read by another task would at most be a briefly
    // garbled debug display, no crash, self-corrects on the next snapshot),
    // while the percent values are real atomics (change every block).
    char widgetLoadIds_[synth::kMaxWidgets][24] = {};
    std::atomic<float> widgetLoadPercent_[synth::kMaxWidgets] = {};
    std::atomic<float> widgetEdgeLoadPercent_[synth::kMaxWidgets] = {};
    std::atomic<uint16_t> widgetLoadCount_{0};
    const Graph *widgetLoadGraph_ = nullptr;
    uint32_t widgetLoadGeneration_ = 0;

    char cvStatusIds_[synth::kMaxWidgets][24] = {};
    std::atomic<bool> cvStatusFound_[synth::kMaxWidgets] = {};
    std::atomic<bool> cvStatusIsInput_[synth::kMaxWidgets] = {};
    std::atomic<float> cvStatusVolts_[synth::kMaxWidgets] = {};
    std::atomic<uint16_t> cvStatusCount_{0};

    char samplerStatusIds_[kMaxSamplerStatus][24] = {};
    std::atomic<float> samplerStatusPos_[kMaxSamplerStatus][kMaxSamplerStatusVoices] = {};
    std::atomic<uint8_t> samplerStatusVoices_[kMaxSamplerStatus] = {};
    std::atomic<uint8_t> samplerStatusCount_{0};

    // P0 baseline diagnostics snapshots (see phaseSnapshot()/
    // blockStatsSnapshot() above) - published once per block from the render
    // task alongside the widget-load sweep, read by any task.
    std::atomic<float> phaseActivityPercent_{0.0f};
    std::atomic<float> phaseRenderPercent_{0.0f};
    std::atomic<float> phaseOutputPercent_{0.0f};
    std::atomic<uint32_t> oscPitchConstant_{0};
    std::atomic<uint32_t> oscPitchAudioRate_{0};
    std::atomic<uint32_t> oscTuneConstant_{0};
    std::atomic<uint32_t> oscTuneAudioRate_{0};
    std::atomic<uint32_t> oscAmpConstant_{0};
    std::atomic<uint32_t> oscAmpAudioRate_{0};
    std::atomic<uint32_t> oscSilentSkipped_{0};
    std::atomic<uint32_t> oscGainConverged_{0};
    std::atomic<uint32_t> fmPitchConstant_{0};
    std::atomic<uint32_t> fmPitchAudioRate_{0};
    std::atomic<uint32_t> fmTuneConstant_{0};
    std::atomic<uint32_t> fmTuneAudioRate_{0};
    std::atomic<uint32_t> fmAmpConstant_{0};
    std::atomic<uint32_t> fmAmpAudioRate_{0};
    std::atomic<uint32_t> fmAmpConstantZero_{0};
    std::atomic<uint32_t> fmSilentSkipped_{0};
    std::atomic<uint32_t> fmGainConverged_{0};
    std::atomic<uint32_t> fmModActive_{0};
    std::atomic<uint32_t> fmFeedbackActive_{0};
    std::atomic<uint32_t> fmSuperSawActive_{0};
    std::atomic<uint32_t> dxHolding_{0};
    std::atomic<uint32_t> dxRamping_{0};
    std::atomic<uint32_t> dxBoundary_{0};
    std::atomic<uint32_t> dxShapeConfigured_{0};
    std::atomic<uint32_t> instancesTotal_{0};
    std::atomic<uint32_t> instancesRendered_{0};
    std::atomic<uint32_t> instancesRenderedWhileIdle_{0};

    std::atomic<uint32_t> renderPeakUs_{0};
    static constexpr uint32_t kTimingHistogramBinWidthUs = 64;
    static constexpr size_t kTimingHistogramBinCount = 128;
    std::atomic<uint32_t> timingHistogram_[kTimingHistogramBinCount] = {};
    std::atomic<uint32_t> renderOverrunCount_{0};
    std::atomic<uint32_t> clippedSamples_{0};
    std::atomic<int64_t> lastAudibleUs_{0};
    std::atomic<uint32_t> midiDropCount_{0};
    std::atomic<uint16_t> activeSoundFontVoices_{0};
    // Loader stages, not byte-exact file progress: SoundFont/WAV parsing has
    // no useful byte callback. Read only by the display task.
    std::atomic<bool> presetLoadActive_{false};
    std::atomic<uint8_t> presetLoadProgress_{0};
    std::atomic<uint32_t> midiVoiceUsagePacked_{0};
    std::atomic<uint32_t> presetChangeSequence_{0};
    std::atomic<uint32_t> underrunResetSequence_{0};
    char midiControlWidgetLabel_[48] = {};
    std::atomic<uint8_t> midiControlKind_{0};
    std::atomic<uint8_t> midiControlDirection_{0};
    std::atomic<uint8_t> midiControlChannel_{0};
    std::atomic<uint8_t> midiControlCc_{0};
    std::atomic<float> midiControlRaw_{0.0f};
    std::atomic<float> midiControlValue_{0.0f};
    std::atomic<uint32_t> midiControlSequence_{0};
    QueueHandle_t midiCcDebugQueue_ = nullptr;
    QueueHandle_t knobActivityQueues_[2] = {};
    MidiCcDebugSnapshot midiCcDebugScratch_{};
    // Render-task-only: newest CC awaiting publishMidiControlActivity (see taskLoop).
    UsbMidiEvent pendingControlActivity_{};
    bool pendingControlActivityValid_ = false;
    uint8_t uiFeedbackDeferredBlocks_ = 0;
    std::atomic<uint32_t> controlDebugDropped_{0};
    std::atomic<uint32_t> voicesCapEventId_{0};
    std::atomic<uint16_t> voicesCapRequested_{0};
    std::atomic<uint16_t> voicesCapEffective_{0};
    std::atomic<uint8_t> voicesCapReason_{0}; // 0 = psram (GraphBuilder's own internal-RAM-fit retry), 1 = cpu (overload watchdog)

    // currentVoiceCount_: the most recently built graph's voice count,
    // updated at the end of every buildFromFile() call (loader task
    // normally, or the render task itself for the very first boot build) -
    // read by the overload watchdog to know what to request one fewer of.
    // Not necessarily the *live* graph's count if a different reload is
    // still fading in, but that's an acceptable proxy here: the watchdog
    // only fires after several continuous seconds of overload, by which
    // point an unrelated concurrent reload is rare, and if it does happen
    // the watchdog simply corrects itself again on its next cycle if still
    // overloaded. cpuReloadRequested_/cpuReloadCeiling_ are the watchdog's
    // one-shot request to the loader task (polled in loaderTaskLoop
    // alongside presetChangedQueue_); cpuReloadPending_ blocks the watchdog
    // from firing again while a previously requested reload hasn't swapped
    // in yet - cleared at swap time in taskLoop.
    std::atomic<uint16_t> currentVoiceCount_{1};
    std::atomic<bool> cpuReloadRequested_{false};
    // Voice count forced by a MIDI In "voices" CV (0 = none) - loader-task-owned, applied to
    // every rebuild of the current preset until a real preset change/save clears it (see
    // loaderTaskLoop/buildFromFile and nodes::midiin::render). Runtime only, never saved.
    uint8_t voicesCvOverride_ = 0;
    std::atomic<bool> cpuReloadPending_{false};
    std::atomic<uint16_t> cpuReloadCeiling_{0};
    std::atomic<bool> outputMuted_{false};
    std::atomic<bool> panicClearMidiRequested_{false};
    std::atomic<bool> panicReloadRequested_{false};
};

namespace
{
constexpr const char *kSynthEngineTag = "synth_engine";
constexpr UBaseType_t kSynthEngineMidiQueueDepth = 128;
// Live-param messages applied per render block; the rest waits for the next block (2.9 ms).
constexpr uint32_t kSynthEngineMaxLiveParamsPerBlock = 8;
// Knob/MIDI activity for the on-device displays. Latest-wins (pushKnobActivity drops the
// oldest entry when full) and the LVGL tick drains it every frame, so a few entries are
// enough; the previous 2 * kMaxConnections = 512 x ~216 B cost ~110 KB PSRAM per sink.
constexpr UBaseType_t kKnobActivityQueueDepth = 16;
constexpr uint32_t kSynthEngineTaskStackSize = 8192; // measured peak ~2.9 KiB (FatSuperSaw boot/reload/render <3 KiB); headroom kept for USB mixing and other DSP paths.
constexpr uint32_t kSynthEngineLoaderTaskStackSize = 6144; // boot/reload/load testing leaves >2 KiB; no render-task DSP buffers

// Real-time budget of one block in microseconds - the time actually
// available between two codec write operations.
constexpr float kSynthEngineBlockBudgetUs = 1000000.0f * static_cast<float>(synth::kBlockSize) / static_cast<float>(synth::kSampleRate);
// EMA smoothing of the CPU-load display: time constant ~ kSynthEngineBlockBudgetUs/kSynthEngineLoadEmaAlpha
// (~53ms at 128/48000), smooths block-to-block jitter for a calmly
// readable percentage display in the browser, without smearing real load
// spikes.
constexpr float kSynthEngineLoadEmaAlpha = 0.05f;
// Knob/CC display feedback runs only while the block has used less than this
// share of its budget so far (the rest is left for output conversion/writes).
constexpr float kSynthEngineUiFeedbackBudgetFraction = 0.65f;
// ...unless it has been deferred this many blocks in a row (~50 ms): then one
// control is flushed anyway, so a permanently busy patch still updates its
// display. A single late block is absorbed by the I2S DMA ring (~30 ms).
constexpr uint8_t kSynthEngineUiFeedbackMaxDeferredBlocks = 17;

// Overload watchdog (see SynthEngine::taskLoop, overloadStartUs_): how far
// above budget audioCoreLoadPercent_ must sit, and for how long continuously,
// before it's treated as "this graph is genuinely too heavy" rather than a
// transient spike (preset reload, MIDI chord burst, live-param flurry - see
// the Audio-Overrun log comment below for the usual causes of those). 130%
// leaves headroom above the ~100% mark real-time playback already tolerates
// briefly; 2s is roughly 38x the EMA's own ~53ms time constant, long enough
// that only sustained load keeps it there.
constexpr float kSynthEngineOverloadPercentThreshold = 130.0f;
constexpr int64_t kSynthEngineOverloadSustainedUs = 2000000;

// Duration of the master-output fade in/out around a preset reload (see
// SynthEngine::outputFadeState_). 8ms is short enough not to be noticeable
// on a preset switch, but long enough (~3 blocks at 128/48000) to smear any
// click artifact from the hard graph swap.
constexpr float kSynthEngineOutputFadeMs = 8.0f;
constexpr size_t kSynthEngineOutputFadeSamples =
    static_cast<size_t>(synth::kSampleRate * kSynthEngineOutputFadeMs / 1000.0f);
constexpr float kSynthEngineOutputFadeStep = 1.0f / static_cast<float>(kSynthEngineOutputFadeSamples);

// Master Clock's own MIDI-CC-learn/mapping - same "runs natively on the ESP
// regardless of whether a browser is even connected" reasoning as Knob's CC
// branch in Graph::handleMidiEvent, but engine-global (not a graph widget) so
// it keeps working across a preset switch/rebuild. Only updates the live bpm
// in RAM - see MasterClock.h's saveMasterClockToFs() comment for why this
// path never touches flash.
inline void handleMasterClockMidi(const UsbMidiEvent &event)
{
    if (event.codeIndex != 0xB) return; // Control Change
    auto &mc = synth::masterClock();
    if (mc.midiCc < 0 || static_cast<uint8_t>(mc.midiCc) != event.data1) return;
    if (mc.midiChannel < 0 || static_cast<uint8_t>(mc.midiChannel) != (event.status & 0x0F)) return;
    if (synth::transport().external())
    {
        mc.takeover.reset(); // the incoming clock leads; afterwards the controller stands anywhere
        return;
    }
    if (!mc.takeover.feed(mc.midiChannel << 8 | mc.midiCc, event.data2, mc.controllerTarget(),
                          static_cast<uint32_t>(esp_timer_get_time() / 1000)))
        return;
    mc.bpm = (static_cast<float>(event.data2) / 127.0f) * mc.maxBpm;
    const int raw = mc.feedbackValue();
    if (raw >= 0)
        mc.midiFeedback = (static_cast<uint32_t>(mc.midiChannel) << 16) |
                          (static_cast<uint32_t>(mc.midiCc) << 8) | raw;
}

// Routes an already parsed frame either to the engine's hardware sinks or to the live graph.
// Runs on the render task: only walks the tree, never parses or frees it (LiveParamMsg.h).
void applyLiveParamMessage(SynthEngine &engine, Graph &graph, cJSON *root)
{
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON *widgetId = cJSON_GetObjectItemCaseSensitive(root, "widgetId");
    cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "params");
    if (cJSON_IsString(type) && strcmp(type->valuestring, "panic") == 0)
    {
        engine.requestPanic();
    }
    else if (cJSON_IsString(type) && strcmp(type->valuestring, "panelClear") == 0)
    {
        const cJSON *element = cJSON_GetObjectItemCaseSensitive(root, "n");
        if (cJSON_IsNumber(element)) panel::unbind(graph, element->valueint);
    }
    else if (cJSON_IsString(type) && strcmp(type->valuestring, "paramUpdate") == 0 &&
             cJSON_IsString(widgetId) && cJSON_IsObject(params))
    {
        if (!engine.applyOutputParam(widgetId->valuestring, params))
        {
            KnobLiveChangeInfo activity;
            graph.applyLiveParams(widgetId->valuestring, params, nullptr, &activity);
            cJSON *parameter = nullptr;
            cJSON_ArrayForEach(parameter, params)
                if (cJSON_IsNumber(parameter) || cJSON_IsString(parameter))
                    if (engine.publishEnvelopeActivity(widgetId->valuestring, parameter->string)) break;
            if (activity.changed)
            {
                engine.publishKnobActivityFromUi(activity.label, activity.channel, activity.cc, activity.raw,
                                                 activity.value);
            }
        }
    }
}

// Render task: reports one changed Knob/Button control per block to the parameter journal
// (ParamJournal.hpp), which decides whether and when it is saved. Copies a few fields and
// posts to a queue.
inline void publishControlChange(Graph &graph)
{
    static_assert(sizeof(WidgetSlot::id) == paramjournal::kWidgetIdLen, "journal widget id size");
    const Graph::ControlChange change = graph.changedControls[graph.changedControlCount - 1];
    if (paramjournal::gQueue == nullptr || change.widget >= graph.widgetCount)
    {
        --graph.changedControlCount;
        return;
    }
    const WidgetSlot &slot = graph.widgets[change.widget];
    const NodeInstance &inst = graph.instances[slot.instanceBase];
    paramjournal::ControlChangeMsg msg{};
    msg.tag = graph.journalTag;
    msg.index = change.side;
    memcpy(msg.widgetId, slot.id, sizeof(msg.widgetId));
    if (change.side & Graph::kPanelSide)
    {
        msg.kind = paramjournal::Kind::Panel;
        msg.index = change.side & ~Graph::kPanelSide;
        msg.a = slot.panel[msg.index];
    }
    else if (slot.type == NodeType::Knob && inst.knob->controls.contains(change.side))
    {
        msg.kind = paramjournal::Kind::Knob;
        msg.a = inst.knob->controls[change.side].raw;
    }
    else if (slot.type == NodeType::Button && inst.button->controls.contains(change.side))
    {
        const auto &control = inst.button->controls[change.side];
        msg.kind = paramjournal::Kind::Button;
        msg.a = static_cast<float>(control.listIndex);
        msg.b = control.wasAbove ? 1.0f : 0.0f;
    }
    else if (slot.type == NodeType::UpDownButton)
    {
        msg.kind = paramjournal::Kind::UpDown;
        msg.a = static_cast<float>(inst.upDownButton->listIndex);
        msg.b = inst.upDownButton->currentValue;
    }
    else if (slot.type == NodeType::DrumSequencer)
    {
        const auto &pattern = inst.drumSequencer->patterns[change.side >> 7];
        const size_t cell = change.side & 127u;
        const float volts = roundf(nodes::drumsequencer::decodeVelocity(pattern.velocity[cell]) * 10.0f) / 10.0f; // 0.1 V steps
        msg.kind = paramjournal::Kind::Cell;
        msg.a = nodes::drumsequencer::cellActive(pattern.active, cell) ? volts : -volts - 1.0f;
    }
    else if (slot.type == NodeType::StepArpeggiator)
    {
        msg.kind = paramjournal::Kind::Step;
        msg.a = inst.stepArp->stepVolts[change.side >> 4][change.side & 15u];
    }
    else if (slot.type == NodeType::Adsr)
    {
        const auto &ramp = inst.adsr->ramp;
        const float values[] = {ramp.attackSec(), ramp.decaySec(), ramp.sustainLevel(), ramp.releaseSec()};
        msg.kind = paramjournal::Kind::Adsr;
        msg.a = values[change.side & 3u];
    }
    else if (slot.type == NodeType::DxEnvelope)
    {
        const size_t index = change.side & 3u;
        msg.kind = paramjournal::Kind::Dx;
        msg.a = change.side < 4 ? inst.dxEnvelope->scheduler.level(index) : inst.dxEnvelope->baseTimes[index];
    }
    else
    {
        --graph.changedControlCount;
        return; // other control types are only saved by the browser
    }
    // Queue full: the change stays pending and is reported with its then newest value.
    if (xQueueSend(paramjournal::gQueue, &msg, 0) == pdTRUE) --graph.changedControlCount;
}

// Loader (or the render task's own boot-time build): re-applies the journaled Knob/Button
// values to a freshly built, not yet live graph - through the same path a live edit takes.
inline void applyParamJournal(Graph &graph, const char *presetPath)
{
    graph.journalTag = paramjournal::attach(presetPath, synth::deviceSettings().paramAutosave);
    paramjournal::forEach([&graph](const paramjournal::Entry &e) {
        cJSON *params = cJSON_CreateObject();
        if (params == nullptr) return;
        if (e.kind == paramjournal::Kind::Knob)
        {
            cJSON_AddNumberToObject(params, "knobIndex", e.index + 1);
            cJSON_AddNumberToObject(params, "raw", static_cast<double>(e.a));
        }
        else if (e.kind == paramjournal::Kind::UpDown)
        {
            cJSON_AddNumberToObject(params, "listIndex", static_cast<double>(e.a));
            cJSON_AddNumberToObject(params, "currentValue", static_cast<double>(e.b));
        }
        else if (e.kind == paramjournal::Kind::Panel)
        {
            cJSON_AddNumberToObject(params, "panelIndex", e.index + 1);
            cJSON_AddNumberToObject(params, "panel", static_cast<double>(e.a));
        }
        else if (e.kind >= paramjournal::Kind::Cell)
        {
            char name[16];
            const int pattern = paramjournal::paramName(e.kind, e.index, name, sizeof(name));
            if (pattern >= 0) cJSON_AddNumberToObject(params, "patternIndex", pattern);
            cJSON_AddNumberToObject(params, name, static_cast<double>(e.a));
        }
        else
        {
            cJSON_AddNumberToObject(params, "buttonIndex", e.index + 1);
            cJSON_AddNumberToObject(params, "listIndex", static_cast<double>(e.a));
            cJSON_AddNumberToObject(params, "wasAbove", static_cast<double>(e.b));
        }
        graph.applyLiveParams(e.widgetId, params, nullptr, nullptr);
        cJSON_Delete(params);
    });
    // Restoring saved values is not a control gesture: nothing to log, nothing to journal again.
    graph.changedControlCount = 0;
    graph.controlDebugEventCount = 0;
    panel::rememberSaved(graph);
}

void destroyPresetDoc(PresetDoc *doc)
{
    if (doc != nullptr)
    {
        doc->~PresetDoc();
        heap_caps_free(doc);
    }
}

PresetDoc *readPresetFile(const char *path, uint32_t reloadGeneration)
{
    // A save that is still parked in PSRAM (PresetWriteCache) is newer than the file.
    size_t bufferSize = 0;
    char *buffer = presetcache::copyPending(path, bufferSize);
    if (buffer == nullptr)
    {
        FILE *f = fopen(path, "rb");
        if (f == nullptr)
        {
            return nullptr;
        }
        fseek(f, 0, SEEK_END);
        const long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size <= 0 || static_cast<size_t>(size) > synth::kMaxPresetBytes)
        {
            fclose(f);
            return nullptr;
        }

        bufferSize = static_cast<size_t>(size);
        buffer = static_cast<char *>(heap_caps_malloc(bufferSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr)
        {
            buffer = static_cast<char *>(heap_caps_malloc(bufferSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        if (buffer == nullptr)
        {
            fclose(f);
            return nullptr;
        }
        const size_t readBytes = fread(buffer, 1, static_cast<size_t>(size), f);
        fclose(f);
        if (readBytes != static_cast<size_t>(size))
        {
            heap_caps_free(buffer);
            return nullptr;
        }
    }
    memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::FileBufferReady);

    void *docStorage = heap_caps_malloc(sizeof(PresetDoc), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (docStorage == nullptr)
    {
        docStorage = heap_caps_malloc(sizeof(PresetDoc), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (docStorage == nullptr)
    {
        heap_caps_free(buffer);
        return nullptr;
    }
    PresetDoc *doc = new (docStorage) PresetDoc();
    memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::PresetDocReady);
    const bool ok = parsePreset(buffer, bufferSize, *doc);
    memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::Parsed);
    heap_caps_free(buffer);
    memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::FileBufferFreed);
    if (!ok)
    {
        destroyPresetDoc(doc);
        return nullptr;
    }
    return doc;
}
} // namespace

inline SynthEngine::TimingSnapshot SynthEngine::consumeTimingSnapshot()
{
    TimingSnapshot snapshot;
    uint32_t counts[kTimingHistogramBinCount];
    for (size_t i = 0; i < kTimingHistogramBinCount; ++i)
    {
        counts[i] = timingHistogram_[i].exchange(0, std::memory_order_relaxed);
        snapshot.sampleCount += counts[i];
    }
    snapshot.peakUs = renderPeakUs_.exchange(0, std::memory_order_relaxed);
    if (snapshot.sampleCount == 0)
    {
        return snapshot;
    }

    const auto percentileUs = [&](uint32_t percentile) {
        const uint32_t target = (snapshot.sampleCount * percentile + 99) / 100;
        uint32_t cumulative = 0;
        for (size_t i = 0; i < kTimingHistogramBinCount; ++i)
        {
            cumulative += counts[i];
            if (cumulative >= target)
            {
                return i + 1 == kTimingHistogramBinCount
                           ? snapshot.peakUs
                           : static_cast<uint32_t>((i + 1) * kTimingHistogramBinWidthUs);
            }
        }
        return snapshot.peakUs;
    };
    snapshot.p50Us = percentileUs(50);
    snapshot.p95Us = percentileUs(95);
    snapshot.p99Us = percentileUs(99);
    return snapshot;
}

inline void SynthEngine::begin(esp_codec_dev_handle_t codecHandle, i2s_chan_handle_t secondaryI2sTxHandle,
                                i2s_chan_handle_t ns4168I2sTxHandle, QueueHandle_t presetChangedQueue, QueueHandle_t liveParamQueue,
                                const char *initialPresetPath, i2s_chan_handle_t esI2sTxHandle)
{
    dsp::initSineLut();    // once, here - never recomputed once the render task starts
    dsp::initVcaExpLut();  // same pattern, see DspPrimitives.h
    dsp::initPow2Lut();    // same pattern, see DspPrimitives.h
    dsp::initTanhLut();    // nonlinear saturation without tanhf() in the audio hot path

    codecHandle_ = codecHandle;
    secondaryI2sTxHandle_ = secondaryI2sTxHandle;
    ns4168I2sTxHandle_ = ns4168I2sTxHandle;
    esI2sTxHandle_ = esI2sTxHandle;
    presetChangedQueue_ = presetChangedQueue;
    liveParamQueue_ = liveParamQueue;
    snprintf(currentPresetPath_, sizeof(currentPresetPath_), "%s", initialPresetPath);
    setCurrentPresetNameFromPath(initialPresetPath);
    snprintf(loaderKnownPresetPath_, sizeof(loaderKnownPresetPath_), "%s", initialPresetPath);

    midiEventQueue_ = xQueueCreate(kSynthEngineMidiQueueDepth, sizeof(UsbMidiEvent));
    panel_.events = xQueueCreate(32, sizeof(panel::Event));
    panel_.changes = xQueueCreateWithCaps(64, sizeof(PanelChange), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (void *memory = heap_caps_calloc(1, sizeof(PanelShared), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))
        panel_.shared = new (memory) PanelShared();
    clockQueue_ = xQueueCreate(32, sizeof(ClockMessage));
    midiCcDebugQueue_ = xQueueCreateWithCaps(16, sizeof(MidiCcDebugSnapshot), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#if defined(CONFIG_APP_ENABLE_LVGL)
    knobActivityQueues_[0] = xQueueCreateWithCaps(kKnobActivityQueueDepth, sizeof(KnobActivity), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (knobActivityQueues_[0] == nullptr) ESP_LOGE(kSynthEngineTag, "Knob display queue allocation failed");
#endif
#if defined(CONFIG_APP_ENABLE_SSD1306)
    knobActivityQueues_[1] = xQueueCreateWithCaps(kKnobActivityQueueDepth, sizeof(KnobActivity), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (knobActivityQueues_[1] == nullptr) ESP_LOGE(kSynthEngineTag, "OLED knob queue allocation failed");
#endif
    if (midiCcDebugQueue_ == nullptr) ESP_LOGE(kSynthEngineTag, "Control console log queue allocation failed");
    liveWavetableQueue_ = xQueueCreate(4, sizeof(LiveWavetableMsg));
    builtGraphQueue_ = xQueueCreate(1, sizeof(BuiltGraphMsg));
    retiredGraphQueue_ = xQueueCreate(2, sizeof(Graph *));

    // Audio and MIDI run on core 1; networking and background tasks use core 0.
    xTaskCreatePinnedToCore(&SynthEngine::taskEntry, "synth_engine", kSynthEngineTaskStackSize, this,
                             configMAX_PRIORITIES - 2, &taskHandle_, 1);

    // Core 0, low priority (like sd_detect) - pure background parsing, must
    // never touch core 1 (render task), see loaderTaskLoop() comment in the
    // header.
    xTaskCreatePinnedToCore(&SynthEngine::loaderTaskEntry, "preset_loader", kSynthEngineLoaderTaskStackSize, this,
                             3, &loaderTaskHandle_, 0);
}

// Render task, once per block.
inline void SynthEngine::handlePanel()
{
    if (panel_.shared == nullptr || panel_.events == nullptr) return;
    Graph &graph = *liveGraph_;
    if (panel_.saved.exchange(false, std::memory_order_acquire)) panel::rememberSaved(graph);
    // No short-circuit: every flag has to be taken back.
    const bool page = panel_.pageChanged.exchange(false, std::memory_order_acquire);
    const bool elements = panel_.elementsChanged.exchange(false, std::memory_order_acquire);
    if (page || elements || panel_.graph != &graph || graph.panelBindingsChanged)
    {
        panel_.graph = &graph;
        graph.panelBindingsChanged = false;
        if (page)
        {
            portENTER_CRITICAL(&panel_.lock);
            panel_.shared->page = panel_.shared->newPage;
            portEXIT_CRITICAL(&panel_.lock);
        }
        uint16_t turn, press;
        panel::boundElements(graph, turn, press);
        panel_.turnBound.store(turn, std::memory_order_relaxed);
        panel_.pressBound.store(press, std::memory_order_relaxed);
        panel::assignPage(graph, panel_.shared->page, panel_.turnFree.load(std::memory_order_relaxed),
                          panel_.pressFree.load(std::memory_order_relaxed), panel_.shared->nextAssignment);
        portENTER_CRITICAL(&panel_.lock);
        panel_.shared->assignment = panel_.shared->nextAssignment;
        portEXIT_CRITICAL(&panel_.lock);
        panel_.sequence.fetch_add(1, std::memory_order_release);
    }

    panel::Event event;
    for (int i = 0; i < 8 && xQueueReceive(panel_.events, &event, 0) == pdTRUE; ++i)
    {
        const bool resets = panel_.resets.load(std::memory_order_relaxed) >> event.element & 1;
        panel::applyEvent(graph, event, resets, panel_.shared->assignment,
                          [&](uint16_t w, uint8_t index, int direction) {
            const WidgetSlot &slot = graph.widgets[w];
            const NodeInstance &inst = graph.instances[slot.instanceBase];
            if (direction != 0) // the pot has to come nearer first: show where the value is
            {
                if (!hasKnobActivitySink()) return;
                const KnobControl &control = inst.knob->controls[index];
                KnobActivity activity{};
                activity.updatedUs = esp_timer_get_time();
                activity.presetSequence = presetChangeSequence();
                activity.controlIndex = index;
                activity.raw = static_cast<uint8_t>(control.raw + 0.5f);
                activity.sourceValue = control.currentValue;
                activity.pickup = static_cast<int8_t>(direction);
                snprintf(activity.sourceId, sizeof(activity.sourceId), "%s", slot.id);
                snprintf(activity.name, sizeof(activity.name), "%s", control.label[0] ? control.label : slot.label);
                snprintf(activity.device, sizeof(activity.device), "Panel %d", event.element + 1);
                pushKnobActivity(activity);
                return;
            }
            PanelChange change{};
            memcpy(change.widget, slot.id, sizeof(change.widget));
            change.type = slot.type;
            change.index = index;
            if (slot.type == NodeType::Knob) change.a = inst.knob->controls[index].raw;
            else if (slot.type == NodeType::Button)
            {
                change.a = inst.button->controls[index].listIndex;
                change.b = inst.button->controls[index].wasAbove ? 1.0f : 0.0f;
            }
            else if (slot.type == NodeType::UpDownButton)
            {
                change.a = inst.upDownButton->listIndex;
                change.b = inst.upDownButton->currentValue;
            }
            else change.a = (slot.type == NodeType::Switch ? inst.switchState.selectIn2 : inst.outputSwitch.selectOut2) ? 1.0f : 0.0f;
            xQueueSend(panel_.changes, &change, 0);
        });
    }
}

inline bool SynthEngine::onMidiEvent(const UsbMidiEvent &event)
{
    if (midiEventQueue_ != nullptr && xQueueSend(midiEventQueue_, &event, 0) == pdTRUE)
    {
        return true;
    }
    midiDropCount_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

inline bool SynthEngine::applyOutputParam(const char *widgetId, cJSON *params)
{
    // "@masterClock" is intercepted earlier, in synth_web_api.hpp's
    // websocket_handler, entirely off this (real-time render) task - see
    // that branch's comment for why.
    size_t idx;
    if (strcmp(widgetId, "@out:usb") == 0) idx = 0;
    else if (strcmp(widgetId, "@out:es8311") == 0) idx = 1;
    else if (strcmp(widgetId, "@out:wm8960") == 0) idx = 2;
    else if (strcmp(widgetId, "@out:ns4168") == 0) idx = 3;
    else return false;

    if (cJSON_IsObject(params))
    {
        cJSON *gain = cJSON_GetObjectItemCaseSensitive(params, "gain");
        if (cJSON_IsNumber(gain))
        {
            float g = static_cast<float>(gain->valuedouble);
            if (g < 0.0f) g = 0.0f;
            if (g > 1.0f) g = 1.0f;
            sink_[idx].gain = g;
        }
        cJSON *mute = cJSON_GetObjectItemCaseSensitive(params, "muted");
        if (cJSON_IsBool(mute))
        {
            sink_[idx].muted = cJSON_IsTrue(mute);
        }
    }
    return true;
}

inline Graph *SynthEngine::buildFromFile(const char *path, uint16_t voiceCeiling, bool allowPreFree, bool forcePreFree)
{
    presetLoadProgress_.store(15, std::memory_order_relaxed); // reading preset JSON
    const uint32_t reloadGeneration = memorydiag::beginReload();
    PresetDoc *doc = readPresetFile(path, reloadGeneration);
    if (doc == nullptr)
    {
        memorydiag::finishReload(reloadGeneration, false);
        ESP_LOGW(kSynthEngineTag, "Preset JSON invalid (%s), keeping current graph", path);
        return nullptr;
    }
    if (voicesCvOverride_ != 0)
    {
        // Only MIDI In widgets whose "voices" input is actually wired follow the CV.
        for (uint16_t c = 0; c < doc->connectionCount; ++c)
        {
            if (strcmp(doc->connections[c].toPort, "voices") != 0) continue;
            for (uint16_t w = 0; w < doc->widgetCount; ++w)
            {
                if (doc->widgets[w].type == NodeType::MidiIn &&
                    strcmp(doc->widgets[w].id, doc->connections[c].toWidget) == 0)
                {
                    doc->widgets[w].params.voices = voicesCvOverride_;
                }
            }
        }
    }

    // A rebuild otherwise briefly needs room for OLD+NEW simultaneously
    // (liveGraph_ still renders while this is being built) - more internal
    // RAM peak than boot ever needed, where the "old" graph is only an empty
    // placeholder. The caller uses the pre-free path for every reload, so
    // topology edits cannot push the new graph's hot buffers into PSRAM.
    // currentVoiceCount_ is written exclusively by the loader task itself
    // (this task here), so the read is the same task, no cross-thread risk.
    const uint16_t requestedVoicesPeek = GraphBuilder::peekRequestedVoices(*doc);
    if (allowPreFree &&
        (forcePreFree || requestedVoicesPeek > currentVoiceCount_.load(std::memory_order_relaxed)))
    {
        ESP_LOGI(kSynthEngineTag, "Preparing %u-voice rebuild - freeing old graph first (brief audio dropout)",
                 static_cast<unsigned>(requestedVoicesPeek));
        preFreeRequested_.store(true, std::memory_order_relaxed);
        // Bounded wait (not forever): the fade-out itself only takes
        // kSynthEngineOutputFadeMs (8ms) + max. one block (~2.7ms) until the render task
        // reacts - 300ms is generous. A timeout simply lets the flow continue
        // unchanged (old graph may still be active, GraphBuilder::build()'s
        // own retry catches a still-too-tight build as before) - safe
        // fallback, no hang.
        int waitedMs = 0;
        while (!preFreeDone_.load(std::memory_order_relaxed) && waitedMs < 300)
        {
            vTaskDelay(pdMS_TO_TICKS(2));
            waitedMs += 2;
        }
        preFreeDone_.store(false, std::memory_order_relaxed);
        memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::OldGraphDestroyed);
    }

    uint16_t requestedVoices = 0;
    uint16_t effectiveVoices = 0;
    presetLoadProgress_.store(35, std::memory_order_relaxed); // graph allocation, SoundFont/WAV loading
    Graph *newGraph = GraphBuilder::build(*doc, &requestedVoices, &effectiveVoices, voiceCeiling);
    memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::GraphBuilt);
    ESP_LOGI(kSynthEngineTag, "Preset loaded: %u widgets, %u connections", doc->widgetCount, doc->connectionCount);
    currentVoiceCount_.store(effectiveVoices, std::memory_order_relaxed);
    if (effectiveVoices < requestedVoices)
    {
        // The watchdog reload always asks for exactly voiceCeiling ==
        // currentVoiceCount_-1 (see taskLoop) and GraphBuilder::build starts
        // its own retry AT that ceiling - so effectiveVoices landing exactly
        // on voiceCeiling (rather than below it) means the ceiling itself
        // was the binding constraint, not a PSRAM-fit issue GraphBuilder hit
        // on its own. The rare case where both apply (ceiling reduces it,
        // *then* it still doesn't fit) is reported as psram, since that's
        // the reason it stopped at the value it actually settled on.
        const bool cpuBound = voiceCeiling < requestedVoices && effectiveVoices == voiceCeiling;
        ESP_LOGW(kSynthEngineTag, "Voice count reduced from %u to %u (%s)", static_cast<unsigned>(requestedVoices),
                 static_cast<unsigned>(effectiveVoices), cpuBound ? "real-time budget" : "did not fit in internal RAM");
        voicesCapRequested_.store(requestedVoices, std::memory_order_relaxed);
        voicesCapEffective_.store(effectiveVoices, std::memory_order_relaxed);
        voicesCapReason_.store(cpuBound ? 1 : 0, std::memory_order_relaxed);
        voicesCapEventId_.fetch_add(1, std::memory_order_relaxed);
    }
    destroyPresetDoc(doc);
    memorydiag::captureReloadPhase(reloadGeneration, memorydiag::ReloadPhase::PresetDocFreed);
    memorydiag::finishReload(reloadGeneration, newGraph != nullptr);
    if (newGraph != nullptr) applyParamJournal(*newGraph, path);
    if (newGraph != nullptr) presetLoadProgress_.store(90, std::memory_order_relaxed);
    return newGraph;
}

inline void SynthEngine::loaderTaskEntry(void *arg)
{
    static_cast<SynthEngine *>(arg)->loaderTaskLoop();
}

inline void SynthEngine::loaderTaskLoop()
{
    for (;;)
    {
        Graph *retiredGraph = nullptr;
        while (retiredGraphQueue_ != nullptr && xQueueReceive(retiredGraphQueue_, &retiredGraph, 0) == pdTRUE)
        {
            retiredGraph->destroy();
            Graph::release(retiredGraph);
        }

        PresetChangedMsg msg;
        // Bounded wait (not portMAX_DELAY) so this loop also notices a
        // cpuReloadRequested_ overload-watchdog request (see taskLoop)
        // promptly instead of only whenever the next real preset save
        // happens to arrive. 200ms is plenty responsive for a reload that's
        // reacting to a multi-second-sustained condition, and this task has
        // nothing else to do while idle anyway.
        const bool gotMsg = xQueueReceive(presetChangedQueue_, &msg, pdMS_TO_TICKS(200)) == pdTRUE;
        while (retiredGraphQueue_ != nullptr && xQueueReceive(retiredGraphQueue_, &retiredGraph, 0) == pdTRUE)
        {
            retiredGraph->destroy();
            Graph::release(retiredGraph);
        }
        const bool panicReload = panicReloadRequested_.exchange(false, std::memory_order_relaxed);
        const bool cpuReload = cpuReloadRequested_.exchange(false, std::memory_order_acquire);
        const uint8_t voicesCvRequest = nodes::midiin::gVoicesCvRequest.exchange(0, std::memory_order_acquire);
        if (gotMsg)
        {
            voicesCvOverride_ = 0; // a new/re-saved preset starts from its own voice setting
        }
        else if (voicesCvRequest != 0 && voicesCvRequest != voicesCvOverride_)
        {
            voicesCvOverride_ = voicesCvRequest;
            ESP_LOGI(kSynthEngineTag, "MIDI In voices CV -> rebuilding with %u voices",
                     static_cast<unsigned>(voicesCvOverride_));
        }
        const bool voicesCvReload = !gotMsg && voicesCvRequest != 0;
        if (!gotMsg && !panicReload && !cpuReload && !voicesCvReload)
        {
            continue;
        }
        if (gotMsg || panicReload)
        {
            underrunResetSequence_.fetch_add(1, std::memory_order_relaxed);
        }

        uint16_t voiceCeiling = SYNTH_VOICE_COUNT;
        const char *path = loaderKnownPresetPath_;
        if (gotMsg)
        {
            path = msg.path;
            snprintf(loaderKnownPresetPath_, sizeof(loaderKnownPresetPath_), "%s", msg.path);
            // A real preset edit (new file, or the same file re-saved with
            // different content) supersedes any pending overload-driven
            // ceiling from a previous, different graph - that ceiling was
            // never about this new content, and GraphBuilder's own
            // internal-RAM-fit retry re-protects memory regardless.
        }
        else if (cpuReload && !panicReload)
        {
            voiceCeiling = cpuReloadCeiling_.load(std::memory_order_relaxed);
        }
        // Every reload must use the same pre-free path as Panic. A topology
        // edit can increase the graph's block-buffer footprint even when the
        // configured voice count stays unchanged. Building beside the old
        // graph then pushes the new graph's hot buffers into PSRAM, which can
        // overload Core 1 until the next Panic reloads from a clean heap.
        Graph *newGraph = buildFromFile(path, voiceCeiling, true, true);
        if (newGraph == nullptr)
        {
            // buildFromFile() already wrote the warning log; the old graph
            // stays untouched, no fade needed.
            if (!gotMsg)
            {
                cpuReloadPending_.store(false, std::memory_order_relaxed);
            }
            if (gotMsg) cancelPresetLoad();
            continue;
        }

        BuiltGraphMsg built;
        // Internal voice-count/Panic rebuilds preserve the live tempo.
        if (!gotMsg) newGraph->presetBpm = -1.0f;
        built.graph = newGraph;
        snprintf(built.path, sizeof(built.path), "%s", path);
        // Blocking send with full timeout: if the render task still holds a
        // previous, unconsumed graph in the queue (fade still running), we
        // wait here rather than silently leaking the freshly built graph via
        // overwrite.
        xQueueSend(builtGraphQueue_, &built, portMAX_DELAY);
    }
}

inline void SynthEngine::taskEntry(void *arg)
{
    static_cast<SynthEngine *>(arg)->taskLoop();
}

inline void SynthEngine::taskLoop()
{
    memorydiag::registerSynthTask(xTaskGetCurrentTaskHandle());
    liveGraph_ = Graph::allocate(); // start silent, never render through a null graph
    if (Graph *initial = buildFromFile(currentPresetPath_, SYNTH_VOICE_COUNT, /*allowPreFree=*/false))
    {
        liveGraph_->destroy();
        Graph::release(liveGraph_);
        liveGraph_ = initial;
    }
    publishMidiVoiceUsage();

    resetMidiControlFeedback();

    static float fadeMulBlock[synth::kBlockSize];
    static float usbL[synth::kBlockSize];
    static float usbR[synth::kBlockSize];
    static float esL[synth::kBlockSize];
    static float esR[synth::kBlockSize];
    static float wmL[synth::kBlockSize];
    static float wmR[synth::kBlockSize];
    static float nsL[synth::kBlockSize];
    static float nsR[synth::kBlockSize];
    static int16_t usbChunk[synth::kBlockSize * 2];
    static int16_t esChunk[synth::kBlockSize * 2];
    static int16_t wmChunk[synth::kBlockSize * 2];
    static int16_t nsChunk[synth::kBlockSize * 2];

    while (true)
    {
        const int64_t iterStartUs = esp_timer_get_time();

        // Per-phase times/counters of this iteration - only needed for the
        // overrun diagnosis below (see its comment), otherwise unused.
        // Practically free (a few registers/stack variables,
        // esp_timer_get_time() is already used everywhere else in the loop).
        int64_t presetReloadUs = 0;
        uint32_t midiEventCount = 0;
        int64_t midiUs = 0;
        uint32_t liveParamCount = 0;
        int64_t liveParamUs = 0;
        advanceTransport(iterStartUs);

        // The loader task (loaderTaskLoop()) has already fully done the JSON
        // parse + GraphBuilder::build before anything happens here - this
        // task only receives the finished Graph*. The actual swap (further
        // down) additionally waits until outputFadeMul_ has been faded out
        // to 0, so it happens in silence instead of audibly clicking. If the
        // next finished graph already arrives during a running fade, it
        // stays in the queue and is only picked up after the current fade
        // completes.
        BuiltGraphMsg builtMsg;
        if (outputFadeState_ == OutputFadeState::Idle && builtGraphQueue_ != nullptr &&
            xQueueReceive(builtGraphQueue_, &builtMsg, 0) == pdTRUE)
        {
            pendingGraph_ = builtMsg.graph;
            snprintf(pendingPresetPath_, sizeof(pendingPresetPath_), "%s", builtMsg.path);
            outputFadeState_ = OutputFadeState::FadingOut;
        }
        // Pre-free request from the loader task (see buildFromFile() and the
        // preFreeRequested_ comment in the header) - temporally exclusive with
        // the pendingGraph_ acceptance above: a pre-free always completes
        // BEFORE the loader task even starts building, so a pendingGraph_
        // can never be pending at the same time.
        else if (outputFadeState_ == OutputFadeState::Idle && preFreeRequested_.load(std::memory_order_relaxed))
        {
            preFreeInFlight_ = true;
            outputFadeState_ = OutputFadeState::FadingOut;
        }

        UsbMidiEvent event;
        {
            const int64_t midiStartUs = esp_timer_get_time();
            if (panicClearMidiRequested_.exchange(false, std::memory_order_relaxed) && midiEventQueue_ != nullptr)
            {
                xQueueReset(midiEventQueue_);
            }
            while (midiEventQueue_ != nullptr && xQueueReceive(midiEventQueue_, &event, 0) == pdTRUE)
            {
                liveGraph_->handleMidiEvent(event);
                handleMasterClockMidi(event);
                // Display-only: keep the newest CC, publish it later when the block has time.
                if (event.codeIndex == 0xB)
                {
                    pendingControlActivity_ = event;
                    pendingControlActivityValid_ = true;
                }
                ++midiEventCount;
            }
            if (midiEventCount != 0)
            {
                publishMidiVoiceUsage();
            }
            handlePanel();
            midiUs = esp_timer_get_time() - midiStartUs;
        }

        LiveParamMsg paramMsg;
        {
            const int64_t liveParamStartUs = esp_timer_get_time();
            // Bounded per block: a flood (slider drag) spreads over the next blocks instead of
            // eating one block's budget.
            while (liveParamCount < kSynthEngineMaxLiveParamsPerBlock && liveParamQueue_ != nullptr &&
                   xQueueReceive(liveParamQueue_, &paramMsg, 0) == pdTRUE)
            {
                applyLiveParamMessage(*this, *liveGraph_, paramMsg.root);
                liveparam::retire(paramMsg.root);
                ++liveParamCount;
            }
            applyLiveWavetables(liveGraph_);
            liveParamUs = esp_timer_get_time() - liveParamStartUs;
        }

        const int64_t renderStartUs = esp_timer_get_time();
        Graph::Outputs gout;
        gout.usbL = usbL; gout.usbR = usbR;
        gout.esL = esL; gout.esR = esR;
        gout.wmL = wmL; gout.wmR = wmR;
        gout.nsL = nsL; gout.nsR = nsR;
        if (micRead_ != nullptr) micRead_(nodes::micin::micInputBlock(), synth::kBlockSize);
        if (wm8960Read_ != nullptr)
            wm8960Read_(nodes::wm8960in::inputBlockL(), nodes::wm8960in::inputBlockR(), synth::kBlockSize);
        liveGraph_->renderBlock(gout, synth::kBlockSize);
        {
            // Silence detector for deferred flash writes (see outputSilentFor). One pass over
            // the active sinks' block - well below the cost of the PCM conversion below.
            constexpr float kAudibleThreshold = 1e-3f;
            bool audible = false;
            const float *bufs[] = {usbL, usbR, esL, esR, wmL, wmR, nsL, nsR};
            for (const float *b : bufs)
            {
                for (size_t i = 0; i < synth::kBlockSize && !audible; ++i)
                    audible = b[i] > kAudibleThreshold || b[i] < -kAudibleThreshold;
                if (audible) break;
            }
            if (audible) lastAudibleUs_.store(esp_timer_get_time(), std::memory_order_relaxed);
        }
        synchronizeMidiControls();
        if (liveGraph_->changedControlCount != 0) publishControlChange(*liveGraph_);
        publishMeterLevels();
        publishWidgetView();
        activeSoundFontVoices_.store(liveGraph_->activeSoundFontVoiceCount(), std::memory_order_relaxed);
        const int64_t renderUs = esp_timer_get_time() - renderStartUs;
        // UI/console feedback for knobs and CCs is lower priority than audio: only
        // spend time on it when this block is well inside its budget, and then for
        // at most one control. Pending entries keep coalescing to their newest value,
        // so a skipped block only delays the display, never the sound.
        const bool uiFeedbackPending = pendingControlActivityValid_ || liveGraph_->controlDebugEventCount != 0;
        if (!uiFeedbackPending)
        {
            uiFeedbackDeferredBlocks_ = 0;
        }
        else if (static_cast<float>(esp_timer_get_time() - iterStartUs) >=
                     kSynthEngineBlockBudgetUs * kSynthEngineUiFeedbackBudgetFraction &&
                 uiFeedbackDeferredBlocks_ < kSynthEngineUiFeedbackMaxDeferredBlocks)
        {
            ++uiFeedbackDeferredBlocks_;
        }
        else
        {
            uiFeedbackDeferredBlocks_ = 0;
            if (pendingControlActivityValid_)
            {
                pendingControlActivityValid_ = false;
                publishMidiControlActivity(pendingControlActivity_);
            }
            liveGraph_->flushControlDebug(midiCcDebugScratch_, [](const MidiCcDebugSnapshot &snapshot, void *context)
            {
                static_cast<SynthEngine *>(context)->publishMidiCcDebugSnapshot(snapshot);
            }, this, 1);
        }
        if (liveGraph_->controlDebugDropped != 0)
        {
            controlDebugDropped_.fetch_add(liveGraph_->controlDebugDropped, std::memory_order_relaxed);
            liveGraph_->controlDebugDropped = 0;
        }

        // Publish once per completed profiling sweep instead of copying every
        // widget ID and atomic value on every audio block.
        const bool widgetLoadGraphChanged = widgetLoadGraph_ != liveGraph_;
        const bool widgetLoadSweepReady = widgetLoadGeneration_ != liveGraph_->widgetLoadGeneration;
        if (widgetLoadGraphChanged || widgetLoadSweepReady)
        {
            const uint16_t widgetLoadN = liveGraph_->widgetCount;
            for (uint16_t i = 0; i < widgetLoadN; ++i)
            {
                memcpy(widgetLoadIds_[i], liveGraph_->widgets[i].id, sizeof(widgetLoadIds_[i]));
                widgetLoadPercent_[i].store(liveGraph_->widgetLoadPercent[i], std::memory_order_relaxed);
                widgetEdgeLoadPercent_[i].store(liveGraph_->widgetEdgeLoadPercent[i], std::memory_order_relaxed);
            }
            widgetLoadCount_.store(widgetLoadN, std::memory_order_relaxed);
            widgetLoadGraph_ = liveGraph_;
            widgetLoadGeneration_ = liveGraph_->widgetLoadGeneration;
        }

        // CV In/Out device status for the web UI's missing-device badge - unconditional every
        // block (unlike the profiler sweep above), so a device dropping out shows up within a
        // poll cycle or two rather than waiting for the next full profiler rotation.
        {
            uint16_t cvN = 0;
            for (uint16_t i = 0; i < liveGraph_->widgetCount && cvN < synth::kMaxWidgets; ++i)
            {
                const NodeType t = liveGraph_->widgets[i].type;
                if (t != NodeType::CvIn && t != NodeType::CvOut &&
                    t != NodeType::DigitalIn && t != NodeType::DigitalOut) continue;
                memcpy(cvStatusIds_[cvN], liveGraph_->widgets[i].id, sizeof(cvStatusIds_[cvN]));
                const NodeInstance &inst = liveGraph_->instances[liveGraph_->widgets[i].instanceBase];
                cvStatusFound_[cvN].store(inst.ioDeviceFound, std::memory_order_relaxed);
                cvStatusIsInput_[cvN].store(t == NodeType::CvIn || t == NodeType::DigitalIn,
                                            std::memory_order_relaxed);
                // DigitalIn's live level is reported through the same "volts" slot as CV In
                // (0/cv::kMaxVolts = LOW/HIGH) so the browser's existing cvStatus consumer needs
                // no new wire format - see synth_web_api.hpp's broadcast_cv_status_tick().
                float volts = 0.0f;
                if (t == NodeType::CvIn) volts = inst.cvIn.lastVolts;
                else if (t == NodeType::DigitalIn) volts = inst.digitalIn.lastLevel ? cv::kMaxVolts : 0.0f;
                cvStatusVolts_[cvN].store(volts, std::memory_order_relaxed);
                ++cvN;
            }
            cvStatusCount_.store(cvN, std::memory_order_relaxed);
        }

        // Sampler playback positions for the web editor's cursor (see samplerStatusAt()).
        {
            uint8_t samplerN = 0;
            for (uint16_t i = 0; i < liveGraph_->widgetCount && samplerN < kMaxSamplerStatus; ++i)
            {
                const WidgetSlot &slot = liveGraph_->widgets[i];
                if (slot.type != NodeType::Sampler) continue;
                memcpy(samplerStatusIds_[samplerN], slot.id, sizeof(samplerStatusIds_[samplerN]));
                const uint8_t voices = static_cast<uint8_t>(
                    slot.instanceCount < kMaxSamplerStatusVoices ? slot.instanceCount : kMaxSamplerStatusVoices);
                for (uint8_t v = 0; v < voices; ++v)
                {
                    const SamplerState &s = liveGraph_->instances[slot.instanceBase + v].sampler;
                    const float pos = s.playing && s.frameCount > 1
                                          ? (static_cast<float>(s.index) + s.frac) / static_cast<float>(s.frameCount - 1)
                                          : -1.0f;
                    samplerStatusPos_[samplerN][v].store(pos, std::memory_order_relaxed);
                }
                samplerStatusVoices_[samplerN].store(voices, std::memory_order_relaxed);
                ++samplerN;
            }
            samplerStatusCount_.store(samplerN, std::memory_order_relaxed);
        }

        // P0 baseline diagnostics: published every block (a handful of plain
        // stores, same cost class as the phase timing itself) - see
        // phaseSnapshot()/blockStatsSnapshot() above. enginestats::lastBlock
        // reflects the block Graph::renderBlock() just finished (its
        // beginBlock() call runs at the very start of that renderBlock, see
        // Graph.h), so this is always one block behind, same staleness as
        // every other render-task-owned diagnostic here.
        phaseActivityPercent_.store(liveGraph_->phaseActivityPercent, std::memory_order_relaxed);
        phaseRenderPercent_.store(liveGraph_->phaseRenderPercent, std::memory_order_relaxed);
        phaseOutputPercent_.store(liveGraph_->phaseOutputPercent, std::memory_order_relaxed);
        const enginestats::BlockCounters &blockStats = enginestats::lastBlock;
        oscPitchConstant_.store(blockStats.oscPitchConstant, std::memory_order_relaxed);
        oscPitchAudioRate_.store(blockStats.oscPitchAudioRate, std::memory_order_relaxed);
        oscTuneConstant_.store(blockStats.oscTuneConstant, std::memory_order_relaxed);
        oscTuneAudioRate_.store(blockStats.oscTuneAudioRate, std::memory_order_relaxed);
        oscAmpConstant_.store(blockStats.oscAmpConstant, std::memory_order_relaxed);
        oscAmpAudioRate_.store(blockStats.oscAmpAudioRate, std::memory_order_relaxed);
        oscSilentSkipped_.store(blockStats.oscSilentSkipped, std::memory_order_relaxed);
        oscGainConverged_.store(blockStats.oscGainConverged, std::memory_order_relaxed);
        fmPitchConstant_.store(blockStats.fmPitchConstant, std::memory_order_relaxed);
        fmPitchAudioRate_.store(blockStats.fmPitchAudioRate, std::memory_order_relaxed);
        fmTuneConstant_.store(blockStats.fmTuneConstant, std::memory_order_relaxed);
        fmTuneAudioRate_.store(blockStats.fmTuneAudioRate, std::memory_order_relaxed);
        fmAmpConstant_.store(blockStats.fmAmpConstant, std::memory_order_relaxed);
        fmAmpAudioRate_.store(blockStats.fmAmpAudioRate, std::memory_order_relaxed);
        fmAmpConstantZero_.store(blockStats.fmAmpConstantZero, std::memory_order_relaxed);
        fmSilentSkipped_.store(blockStats.fmSilentSkipped, std::memory_order_relaxed);
        fmGainConverged_.store(blockStats.fmGainConverged, std::memory_order_relaxed);
        fmModActive_.store(blockStats.fmModActive, std::memory_order_relaxed);
        fmFeedbackActive_.store(blockStats.fmFeedbackActive, std::memory_order_relaxed);
        fmSuperSawActive_.store(blockStats.fmSuperSawActive, std::memory_order_relaxed);
        dxHolding_.store(blockStats.dxHolding, std::memory_order_relaxed);
        dxRamping_.store(blockStats.dxRamping, std::memory_order_relaxed);
        dxBoundary_.store(blockStats.dxBoundary, std::memory_order_relaxed);
        dxShapeConfigured_.store(blockStats.dxShapeConfigured, std::memory_order_relaxed);
        instancesTotal_.store(blockStats.instancesTotal, std::memory_order_relaxed);
        instancesRendered_.store(blockStats.instancesRendered, std::memory_order_relaxed);
        instancesRenderedWhileIdle_.store(blockStats.instancesRenderedWhileIdle, std::memory_order_relaxed);
        // The actual ESP_LOGI print deliberately does NOT happen here: a
        // real hardware run showed this render task's own periodic log call
        // blocking long enough (~2ms, UART write) to single-handedly cause
        // "Audio-Overrun" on the very block it logged from - the exact
        // failure mode plan section 7 already warned about for a different
        // diagnostic ("Logging außerhalb des Audiotasks ausführen"), which
        // this diagnostic itself violated at first. Fixed by moving the
        // actual logging to Feature::Synth::log_p0_baseline_tick()
        // (synth_manager.hpp), polled from app_main's own task (main.cpp) -
        // this render task only ever publishes plain atomic stores above.

        // Host audio (USB speaker-OUT) arrives as its own streaming ring;
        // mix it into the ES8311 master block here (host plays on its own
        // speakers). The three output widgets independently control WHICH
        // signal stream goes out per sink (see below).
        if (mixHostIn_ != nullptr)
        {
            mixHostIn_(esL, esR, synth::kBlockSize);
        }

        // Sample-accurate fade multiplier for this block, see
        // outputFadeState_ declaration. Multiplied below with sink_[idx].gain
        // before converting to PCM - so the actual sink gain/mute path stays
        // unchanged and the fade only layers additively on top.
        const float masterVolume = outputMuted_.load(std::memory_order_relaxed) ? 0.0f : synth::deviceSettings().volume;
        const float masterVolumeTarget = masterVolume * masterVolume;
        for (size_t i = 0; i < synth::kBlockSize; ++i)
        {
            switch (outputFadeState_)
            {
            case OutputFadeState::FadingOut:
                outputFadeMul_ -= kSynthEngineOutputFadeStep;
                if (outputFadeMul_ < 0.0f) outputFadeMul_ = 0.0f;
                break;
            case OutputFadeState::FadingIn:
                outputFadeMul_ += kSynthEngineOutputFadeStep;
                if (outputFadeMul_ > 1.0f) outputFadeMul_ = 1.0f;
                break;
            case OutputFadeState::Idle:
                break;
            }
            // Device-wide master volume (DeviceSettings.h), one-pole smoothed so a CC sweep
            // doesn't zipper. Only scales the block - the fade-state checks below still
            // read the bare outputFadeMul_.
            masterVolumeMul_ += (masterVolumeTarget - masterVolumeMul_) * 0.002f;
            fadeMulBlock[i] = outputFadeMul_ * masterVolumeMul_;
        }

        // Fade-out done (output at zero) -> only now perform the swap.
        // pendingGraph_ is already fully parsed/built by the loader task (see
        // loaderTaskLoop()) - only releasing the old graph plus a pointer
        // write remains here, both fast enough for the block budget.
        if (outputFadeState_ == OutputFadeState::FadingOut && outputFadeMul_ <= 0.0f && preFreeInFlight_)
        {
            // Pre-free instead of a normal swap: no new graph is ready,
            // liveGraph_ is only reset to the empty boot placeholder, so the
            // loader task can start the subsequent rebuild with maximum free
            // internal RAM (see preFreeRequested_ comment in the header and
            // buildFromFile()). Deliberately no fading in - the placeholder
            // is silent anyway, the next real pendingGraph_ swap threads
            // itself back in normally.
            liveGraph_->destroy();
            Graph::release(liveGraph_);
            liveGraph_ = Graph::allocate();
            publishMidiVoiceUsage();
            preFreeInFlight_ = false;
            preFreeRequested_.store(false, std::memory_order_relaxed);
            preFreeDone_.store(true, std::memory_order_relaxed);
            outputFadeState_ = OutputFadeState::Idle;
        }
        else if (outputFadeState_ == OutputFadeState::FadingOut && outputFadeMul_ <= 0.0f)
        {
            const int64_t swapStartUs = esp_timer_get_time();
            Graph *retiredGraph = liveGraph_;
            liveGraph_ = pendingGraph_;
            pendingGraph_ = nullptr;
            publishMidiVoiceUsage();
            resetMidiControlFeedback();
            if (synth::gMidiSend != nullptr) synth::gMidiSend(0, 0, 0, 0, synth::sampleTimeUs(0)); // notes of the old patch
            // A preset save/reload is a full runtime reset. Drop queued MIDI
            // and stale live-param messages, same cleanup effect as Panic.
            if (midiEventQueue_ != nullptr)
            {
                xQueueReset(midiEventQueue_);
            }
            // Each live-param message owns a parsed JSON tree: hand them back instead of
            // xQueueReset, which would leak them.
            LiveParamMsg staleParam;
            while (liveParamQueue_ != nullptr && xQueueReceive(liveParamQueue_, &staleParam, 0) == pdTRUE)
            {
                liveparam::retire(staleParam.root);
            }
            // Same for live wavetable edits - but each message owns a bank
            // reference, so drain-and-release instead of xQueueReset.
            applyLiveWavetables(nullptr);
            if (xQueueSend(retiredGraphQueue_, &retiredGraph, 0) != pdTRUE)
            {
                // Queue depth two is sufficient because the loader serializes
                // builds. Keep a leak impossible if that invariant changes.
                retiredGraph->destroy();
                Graph::release(retiredGraph);
            }
            snprintf(currentPresetPath_, sizeof(currentPresetPath_), "%s", pendingPresetPath_);
            setCurrentPresetNameFromPath(currentPresetPath_);
            presetChangeSequence_.fetch_add(1, std::memory_order_release);
            presetLoadProgress_.store(100, std::memory_order_relaxed);
            presetLoadActive_.store(false, std::memory_order_release);
            presetReloadUs = esp_timer_get_time() - swapStartUs;
            outputFadeState_ = OutputFadeState::FadingIn;
            // A freshly swapped-in graph deserves a fresh read on whether it
            // overloads - reset the watchdog's streak timer regardless of
            // whether this swap was itself the watchdog's own doing (clearing
            // cpuReloadPending_ either way: if it wasn't pending, this is a
            // harmless no-op store).
            overloadStartUs_ = 0;
            cpuReloadPending_.store(false, std::memory_order_relaxed);
        }
        else if (outputFadeState_ == OutputFadeState::FadingIn && outputFadeMul_ >= 1.0f)
        {
            outputFadeState_ = OutputFadeState::Idle;
        }

        // --- USB-Out-Widget (Device->Host, "USB-Mikrofon") ---
        const SinkParams &usbSink = sink_[0];
        if (submitOut_ != nullptr && !usbSink.muted && usbSink.gain > 0.0f)
        {
            for (size_t i = 0; i < synth::kBlockSize; ++i)
            {
                const float gain = usbSink.gain * fadeMulBlock[i];
                float l = usbL[i] * gain, r = usbR[i] * gain;
                if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                usbChunk[i * 2 + 0] = static_cast<int16_t>(l * 32767.0f);
                usbChunk[i * 2 + 1] = static_cast<int16_t>(r * 32767.0f);
            }
            submitOut_(usbChunk, sizeof(usbChunk) / sizeof(usbChunk[0]));
        }

        const int64_t preWriteProcessEndUs = esp_timer_get_time();
        const uint32_t preWriteProcessUs = static_cast<uint32_t>(preWriteProcessEndUs - iterStartUs);
        const int64_t postRenderUs = preWriteProcessEndUs - renderStartUs - renderUs;

        // esp_codec_dev_write() blocks until the codec driver has DMA space
        // again - under healthy operation this is the actual clocking wait
        // (keeps the block rhythm, see comment above) and therefore
        // deliberately NOT part of processUs/the overrun above. But if a
        // SINGLE write call itself becomes many times slower than the budget
        // than usual, that is a real, so far blind spot here: the time would
        // not be logged anywhere, even though exactly there (while the render
        // task waits for the next DMA-done interrupt) a system-wide stall -
        // e.g. a flash-cache lock through an NVS write operation, or an
        // interrupt storm/a long ISR elsewhere (candidate: Ethernet link
        // change) - can very well let the codec run dry. Separate log branch
        // below, independent of the processUs overrun above.
        int64_t esConvertUs = 0;
        int64_t esWriteUs = 0;
        if (codecHandle_ != nullptr)
        {
            const int64_t esConvertStartUs = esp_timer_get_time();
            const SinkParams &esSyn = sink_[1];
            static int16_t s_lastEsL = 0;
            static int64_t s_lastEsClickLogUs = 0;
            int32_t esMaxStep = 0;
            int16_t esPrev = s_lastEsL;
            if (esSyn.muted || esSyn.gain <= 0.0f)
            {
                memset(esChunk, 0, sizeof(esChunk));
                esMaxStep = esPrev < 0 ? -static_cast<int32_t>(esPrev) : static_cast<int32_t>(esPrev);
                esPrev = 0;
            }
            else
            {
                for (size_t i = 0; i < synth::kBlockSize; ++i)
                {
                    const float gain = esSyn.gain * fadeMulBlock[i];
                    float l = esL[i] * gain, r = esR[i] * gain;
                    if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                    if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                    esChunk[i * 2 + 0] = static_cast<int16_t>(l * 32767.0f);
                    esChunk[i * 2 + 1] = static_cast<int16_t>(r * 32767.0f);
                    const int32_t step = static_cast<int32_t>(esChunk[i * 2]) - static_cast<int32_t>(esPrev);
                    const int32_t absStep = step < 0 ? -step : step;
                    if (absStep > esMaxStep) esMaxStep = absStep;
                    esPrev = esChunk[i * 2];
                }
            }
            s_lastEsL = esPrev;
            const int64_t esNowUs = esp_timer_get_time();
            if (esMaxStep > 20000 && esNowUs - s_lastEsClickLogUs > 100000) {
                s_lastEsClickLogUs = esNowUs;
                discontinuityReport.publish({"ES8311", esMaxStep});
            }
            esConvertUs = esp_timer_get_time() - esConvertStartUs;
            static bool s_esTxEnabled = false;
            if (!s_esTxEnabled)
            {
                s_esTxEnabled = true;
                if (esI2sTxHandle_ != nullptr)
                    i2s_channel_enable(esI2sTxHandle_);
            }
            const int64_t esWriteStartUs = esp_timer_get_time();
            esp_codec_dev_write(codecHandle_, esChunk, sizeof(esChunk));
            esWriteUs = esp_timer_get_time() - esWriteStartUs;
        }
        // Raw-I2S sinks (WM8960, NS4168): float -> int16 with the sink's gain/mute and the master
        // fade, a click detector, then a blocking DMA write.
        struct RawSinkState
        {
            int16_t lastL = 0;
            int64_t lastClickLogUs = 0;
            bool txEnabled = false; // channel enabled with the first block, see esI2sTxHandle_
        };
        auto writeRawI2sSink = [&](i2s_chan_handle_t handle, const SinkParams &syn, const float *L,
                                   const float *R, int16_t *chunk, RawSinkState &state, const char *name,
                                   int64_t &convertUs, int64_t &writeUs) {
            const int64_t convertStartUs = esp_timer_get_time();
            int32_t maxStep = 0;
            uint32_t clippedSamples = 0;
            int16_t prev = state.lastL;
            if (syn.muted || syn.gain <= 0.0f)
            {
                memset(chunk, 0, sizeof(int16_t) * synth::kBlockSize * 2);
                maxStep = prev < 0 ? -static_cast<int32_t>(prev) : static_cast<int32_t>(prev);
                prev = 0;
            }
            else
            {
                for (size_t i = 0; i < synth::kBlockSize; ++i)
                {
                    const float gain = syn.gain * fadeMulBlock[i];
                    float l = L[i] * gain, r = R[i] * gain;
                    if (fabsf(l) > 1.0f || fabsf(r) > 1.0f) ++clippedSamples;
                    if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                    if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                    chunk[i * 2 + 0] = static_cast<int16_t>(l * 32767.0f);
                    chunk[i * 2 + 1] = static_cast<int16_t>(r * 32767.0f);
                    const int32_t step = static_cast<int32_t>(chunk[i * 2]) - static_cast<int32_t>(prev);
                    const int32_t absStep = step < 0 ? -step : step;
                    if (absStep > maxStep) maxStep = absStep;
                    prev = chunk[i * 2];
                }
            }
            state.lastL = prev;
            if (clippedSamples != 0) clippedSamples_.fetch_add(clippedSamples, std::memory_order_relaxed);
            const int64_t nowUs = esp_timer_get_time();
            if (maxStep > 20000 && nowUs - state.lastClickLogUs > 100000) {
                state.lastClickLogUs = nowUs;
                discontinuityReport.publish({name, maxStep});
            }
            convertUs = esp_timer_get_time() - convertStartUs;
            if (!state.txEnabled)
            {
                state.txEnabled = true;
                i2s_channel_enable(handle);
            }
            const int64_t writeStartUs = esp_timer_get_time();
            size_t bytesWritten = 0;
            i2s_channel_write(handle, chunk, sizeof(int16_t) * synth::kBlockSize * 2, &bytesWritten, portMAX_DELAY);
            writeUs = esp_timer_get_time() - writeStartUs;
        };
        static RawSinkState s_wmState;
        static RawSinkState s_nsState;
        int64_t wmConvertUs = 0;
        int64_t wmWriteUs = 0;
        int64_t nsConvertUs = 0;
        int64_t nsWriteUs = 0;
        if (secondaryI2sTxHandle_ != nullptr)
            writeRawI2sSink(secondaryI2sTxHandle_, sink_[2], wmL, wmR, wmChunk, s_wmState, "Audio chip",
                            wmConvertUs, wmWriteUs);
        if (ns4168I2sTxHandle_ != nullptr)
            writeRawI2sSink(ns4168I2sTxHandle_, sink_[3], nsL, nsR, nsChunk, s_nsState, "Speaker",
                            nsConvertUs, nsWriteUs);

        // CPU load excludes only the blocking DMA waits. Both codec conversion
        // paths and their signal-discontinuity scans are real Core-1 work and
        // therefore belong in the render budget and overload watchdog.
        const uint32_t processUs = static_cast<uint32_t>(
            static_cast<int64_t>(preWriteProcessUs) + esConvertUs + wmConvertUs + nsConvertUs);
        uint32_t peak = renderPeakUs_.load(std::memory_order_relaxed);
        if (processUs > peak) renderPeakUs_.store(processUs, std::memory_order_relaxed);
        size_t timingBin = processUs / kTimingHistogramBinWidthUs;
        if (timingBin >= kTimingHistogramBinCount) timingBin = kTimingHistogramBinCount - 1;
        timingHistogram_[timingBin].fetch_add(1, std::memory_order_relaxed);
        const int64_t timingNowUs = esp_timer_get_time();
        if (static_cast<float>(processUs) > kSynthEngineBlockBudgetUs)
        {
            renderOverrunCount_.fetch_add(1, std::memory_order_relaxed);
            static int64_t s_lastOverrunLogUs = 0;
            if (timingNowUs - s_lastOverrunLogUs > 100000)
            {
                s_lastOverrunLogUs = timingNowUs;
                overrunReport.publish({processUs, static_cast<uint32_t>(kSynthEngineBlockBudgetUs),
                                       static_cast<uint32_t>(presetReloadUs), static_cast<uint32_t>(midiEventCount),
                                       static_cast<uint32_t>(midiUs), static_cast<uint32_t>(liveParamCount),
                                       static_cast<uint32_t>(liveParamUs), static_cast<uint32_t>(renderUs),
                                       static_cast<uint32_t>(postRenderUs), static_cast<uint32_t>(esConvertUs),
                                       static_cast<uint32_t>(wmConvertUs), static_cast<uint32_t>(nsConvertUs)});
            }
        }
        const float instLoadPercent = 100.0f * static_cast<float>(processUs) / kSynthEngineBlockBudgetUs;
        const float prevLoad = audioCoreLoadPercent_.load(std::memory_order_relaxed);
        const float smoothedLoad = prevLoad + kSynthEngineLoadEmaAlpha * (instLoadPercent - prevLoad);
        audioCoreLoadPercent_.store(smoothedLoad, std::memory_order_relaxed);

        const uint16_t currentVoices = currentVoiceCount_.load(std::memory_order_relaxed);
        if (smoothedLoad >= kSynthEngineOverloadPercentThreshold && currentVoices > 1 &&
            !cpuReloadPending_.load(std::memory_order_relaxed))
        {
            if (overloadStartUs_ == 0)
            {
                overloadStartUs_ = timingNowUs;
            }
            else if (timingNowUs - overloadStartUs_ >= kSynthEngineOverloadSustainedUs)
            {
                cpuReloadCeiling_.store(static_cast<uint16_t>(currentVoices - 1), std::memory_order_relaxed);
                cpuReloadPending_.store(true, std::memory_order_relaxed);
                cpuReloadRequested_.store(true, std::memory_order_release);
                overloadStartUs_ = 0;
            }
        }
        else
        {
            overloadStartUs_ = 0;
        }

        // >2x budget for the ENTIRE iteration (processing + both blocking
        // write calls) cannot arise under normal DMA buffering from merely
        // waiting for the next buffer - points to a real system stall during
        // a write call (see comment above). "else if": no double log if the
        // processUs overrun above already fired.
        const int64_t totalIterUs = static_cast<int64_t>(processUs) + esWriteUs + wmWriteUs + nsWriteUs;
        // Rate-limited to >=100ms between log lines: at the default 115200 baud, one of these
        // ~250-char lines takes ~20ms to transmit over UART/USB-CDC - blocking, since the
        // ESP_LOGW call itself doesn't return until the driver has queued/sent the bytes. Left
        // unthrottled, a single genuine stall's log line becomes its own next stall (the next
        // iteration's write calls queue up behind the still-draining previous log line), which
        // then logs again, forever - a self-sustaining feedback loop indistinguishable in the
        // log from a real recurring hardware stall. Confirmed live: unthrottled, this fired on
        // 1889 of ~1900 blocks in an 8s window with esWrite pinned at ~8ms (log-transmission
        // time), not the periodic burst a real intermittent stall would show.
        static int64_t s_lastStallLogUs = 0;
        if (!(static_cast<float>(processUs) > kSynthEngineBlockBudgetUs) &&
            static_cast<float>(totalIterUs) > 2.0f * kSynthEngineBlockBudgetUs &&
            timingNowUs - s_lastStallLogUs > 100000)
        {
            s_lastStallLogUs = timingNowUs;
            stallReport.publish({static_cast<uint32_t>(totalIterUs), processUs, static_cast<uint32_t>(esWriteUs),
                                 static_cast<uint32_t>(wmWriteUs), static_cast<uint32_t>(nsWriteUs)});
        }
    }
}
