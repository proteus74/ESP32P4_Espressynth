#include "touch_ui.hpp"

#include "app_core.hpp"
#include "version.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "MemoryDiagnostics.h"
#include "KnobActivityOverlay.h"
#include "PageControlsView.h"

#include <algorithm>
#include <cstdarg>
#include <atomic>
#include <cstdio>
#include <cstring>

// The touch UI is built here at start-up from the display resolution - one layout for every
// panel from 800x480 up. Element sizes are fixed pixels (those of the former 800x480 EEZ
// Studio layout, kept for reference in eezstudio/); what is anchored to the right or bottom
// edge stays there, and the content window takes whatever room a larger panel adds.
namespace {

constexpr int32_t kHeaderHeight = 44;
constexpr int32_t kStatusHeight = 40;
constexpr int32_t kSidebarWidth = 184;
constexpr int32_t kSideButtonHeight = 61;
constexpr int32_t kTitleBarHeight = 56; // preset list and settings title bars
constexpr int32_t kBackButtonWidth = 150;

struct Ui {
    int32_t width, height;      // display resolution
    lv_obj_t *main, *settings;  // the two screens
    lv_obj_t *preset;           // header display: preset number and name
    lv_obj_t *window, *presets; // content window and the preset table inside it
    lv_obj_t *save;             // "Save Parameter" button
    lv_obj_t *bpm, *volume, *midi, *ip, *voices, *underruns, *psram, *sysram;
    lv_obj_t *core_label[2], *core_bar[2];
    lv_obj_t *autosave, *settings_status, *ssid, *password, *keyboard;
} ui{};

int32_t content_width() { return ui.width - kSidebarWidth - 1; } // window minus its right frame line
int32_t popup_width() { return std::min<int32_t>(560, ui.width - 40); }
int32_t popup_list_height() { return ui.height - 100; }

lv_timer_t *s_timer = nullptr;
// PSRAM, allocated on first use: 8.7 KB that only the preset table reads.
UiPresetList &preset_list()
{
    static auto *list = static_cast<UiPresetList *>(heap_caps_calloc(1, sizeof(UiPresetList), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return *list;
}
UiTabList *s_tab_list = nullptr; // allocated in PSRAM on first use
lv_obj_t *s_pages_box = nullptr;  // open Pages popup, closed again on a preset change
lv_obj_t *s_page_loading = nullptr;
char s_page_id[sizeof(UiTabList::ids[0])] = {}; // page shown in the content window, "" = none
PageControlsView s_page_view;
KnobActivityOverlay s_knob_overlay;
uint32_t s_knob_preset_sequence = UINT32_MAX;
UiPageControls *s_cached_pages[UI_TAB_CAPACITY] = {};
bool s_page_requested[UI_TAB_CAPACITY] = {};
bool s_page_fetching = false, s_tabs_fetching = false, s_presets_ready = false;
int64_t s_presets_loaded_us = 0;

int cached_page_index(const char *pageId)
{
    if (s_tab_list != nullptr)
        for (uint16_t i = 0; i < s_tab_list->count; ++i)
            if (strcmp(s_tab_list->ids[i], pageId) == 0) return i;
    return -1;
}

void clear_page_cache()
{
    s_page_view.clear();
    for (auto *&page : s_cached_pages) {
        heap_caps_free(page);
        page = nullptr;
    }
    memset(s_page_requested, 0, sizeof(s_page_requested));
    heap_caps_free(s_tab_list);
    s_tab_list = nullptr;
    s_page_fetching = s_tabs_fetching = false;
}

enum class DataKind : uint8_t { Page, Tabs, Presets };
struct DataRequest {
    DataKind kind;
    uint32_t generation;
    uint32_t presetSequence;
    char pageId[sizeof(s_page_id)];
};
struct DataResult {
    DataRequest request;
    void *data;
};
QueueHandle_t s_data_requests = nullptr, s_data_results = nullptr;
std::atomic<uint32_t> s_data_generation[3]{};
DataRequest s_pending_data[3]{};
bool s_data_pending[3]{};

// UI owns pending requests. Queue writes never block LVGL; newer selections replace
// requests not yet sent. The worker only owns file I/O and its result allocation.
bool request_data(DataKind kind, const char *pageId = nullptr)
{
    if (s_data_requests == nullptr) return false;
    const unsigned index = static_cast<unsigned>(kind);
    auto &request = s_pending_data[index];
    request = {kind, ++s_data_generation[index], s_knob_preset_sequence, {}};
    snprintf(request.pageId, sizeof(request.pageId), "%s", pageId != nullptr ? pageId : s_page_id);
    s_data_pending[index] = true;
    if (kind == DataKind::Page) s_page_fetching = true;
    if (kind == DataKind::Tabs) s_tabs_fetching = true;
    return true;
}

void prefetch_pages()
{
    if (s_tab_list == nullptr || s_page_fetching) return;
    for (uint16_t i = 0; i < s_tab_list->count; ++i)
        if (s_cached_pages[i] == nullptr && !s_page_requested[i]) {
            if (request_data(DataKind::Page, s_tab_list->ids[i])) s_page_requested[i] = true;
            return;
        }
}

void dispatch_data_requests()
{
    if (s_data_requests == nullptr) return;
    for (unsigned i = 0; i < 3; ++i)
        if (s_data_pending[i] && xQueueSend(s_data_requests, &s_pending_data[i], 0) == pdTRUE)
            s_data_pending[i] = false;
}

void data_worker(void *)
{
    DataRequest request{};
    for (;;) {
        xQueueReceive(s_data_requests, &request, portMAX_DELAY);
        const unsigned index = static_cast<unsigned>(request.kind);
        if (request.generation != s_data_generation[index].load()) continue;
        const size_t size = request.kind == DataKind::Page ? sizeof(UiPageControls)
                          : request.kind == DataKind::Tabs ? sizeof(UiTabList) : sizeof(UiPresetList);
        void *data = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        bool loaded = false;
        if (data != nullptr) {
            switch (request.kind) {
            case DataKind::Page: loaded = ui_list_page_controls(request.pageId, static_cast<UiPageControls *>(data)); break;
            case DataKind::Tabs: loaded = ui_list_tabs(static_cast<UiTabList *>(data)); break;
            case DataKind::Presets: loaded = ui_list_presets(static_cast<UiPresetList *>(data)); break;
            }
        }
        if (!loaded) {
            heap_caps_free(data);
            data = nullptr;
            ESP_LOGW("TouchUI", "Could not load display data (kind %u)", index);
        }
        DataResult result{request, data};
        // Only this worker may wait for result capacity. LVGL always polls with zero timeout.
        xQueueSend(s_data_results, &result, portMAX_DELAY);
    }
}

void action_panic(lv_event_t *) { ui_synth_panic(); }
void action_next_preset(lv_event_t *) { ui_synth_step_preset(1); }
void action_previous_preset(lv_event_t *) { ui_synth_step_preset(-1); }

void action_open_preset_list(lv_event_t *)
{
    Feature::TouchUI::show_preset_list();
}

void action_back_to_main(lv_event_t *)
{
    lv_obj_add_flag(lv_win_get_header(ui.window), LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui.presets, LV_OBJ_FLAG_HIDDEN);
    s_page_view.setHidden(false);
    if (s_page_loading != nullptr) lv_obj_remove_flag(s_page_loading, LV_OBJ_FLAG_HIDDEN);
}

// (Re)builds the controls of s_page_id in the content window from the active preset.
void show_page()
{
    if (s_page_id[0] == '\0') return;
    const int index = cached_page_index(s_page_id);
    if (index >= 0 && s_cached_pages[index] != nullptr) {
        if (s_page_loading != nullptr) lv_obj_delete(s_page_loading);
        s_page_loading = nullptr;
        s_page_view.show(lv_win_get_content(ui.window), *s_cached_pages[index], s_page_id);
        s_page_view.setHidden(!lv_obj_has_flag(ui.presets, LV_OBJ_FLAG_HIDDEN));
        return;
    }
    // Old controls must not send parameters to a newly selected preset while loading.
    s_page_view.setHidden(true);
    if (s_page_loading == nullptr)
        s_page_loading = lv_label_create(lv_win_get_content(ui.window));
    lv_label_set_text(s_page_loading, request_data(DataKind::Page) ? "Loading page..." : "Could not load the page");
    if (!lv_obj_has_flag(ui.presets, LV_OBJ_FLAG_HIDDEN)) lv_obj_add_flag(s_page_loading, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(s_page_loading, LV_OBJ_FLAG_HIDDEN);
}

void action_select_page(lv_event_t *e)
{
    const auto index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (s_tab_list == nullptr || index >= s_tab_list->count) return;
    snprintf(s_page_id, sizeof(s_page_id), "%s", s_tab_list->ids[index]);
    show_page();
    // Async: this handler runs on a button inside the box being closed.
    if (s_pages_box != nullptr) lv_msgbox_close_async(s_pages_box);
}

void populate_pages();

void action_open_pages(lv_event_t *)
{
    if (s_pages_box != nullptr) return;
    lv_obj_t *box = lv_msgbox_create(nullptr);
    s_pages_box = box;
    lv_obj_add_event_cb(box, [](lv_event_t *) { s_pages_box = nullptr; }, LV_EVENT_DELETE, nullptr);
    lv_obj_set_width(box, popup_width());
    lv_obj_set_style_text_font(lv_msgbox_add_title(box, "Pages"), &lv_font_montserrat_18, 0);
    // Tapping the dimmed backdrop (outside the box) closes the popup.
    lv_obj_add_event_cb(lv_obj_get_parent(box), [](lv_event_t *e) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e))
            lv_msgbox_close(static_cast<lv_obj_t *>(lv_event_get_user_data(e)));
    }, LV_EVENT_CLICKED, box);

    lv_obj_t *content = lv_msgbox_get_content(box);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    if (s_tab_list != nullptr) populate_pages();
    else lv_label_set_text(lv_label_create(content), (s_tabs_fetching || request_data(DataKind::Tabs)) ? "Loading pages..." : "Could not load the pages");
}

void populate_pages()
{
    if (s_pages_box == nullptr) return;
    lv_obj_t *content = lv_msgbox_get_content(s_pages_box);
    lv_obj_clean(content);
    lv_obj_t *list = lv_list_create(content);
    lv_obj_set_size(list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(list, popup_list_height(), 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    for (uint16_t i = 0; i < s_tab_list->count; ++i) {
        lv_obj_t *button = lv_list_add_button(list, nullptr, s_tab_list->titles[i]);
        lv_obj_set_height(button, 60);
        lv_obj_set_style_text_font(button, &lv_font_montserrat_18, 0);
        lv_obj_add_event_cb(button, action_select_page, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
    }
}

void populate_presets()
{
    lv_obj_t *table = ui.presets;
    lv_table_set_row_count(table, preset_list().count + 1);
    lv_table_set_column_count(table, 4);
    // "#" fixed, the rest shares the window width: no horizontal scrolling, long texts wrap.
    const int32_t rest = content_width() - 55;
    lv_table_set_column_width(table, 0, 55);
    lv_table_set_column_width(table, 1, rest * 30 / 100);
    lv_table_set_column_width(table, 2, rest * 45 / 100);
    lv_table_set_column_width(table, 3, rest - rest * 30 / 100 - rest * 45 / 100);
    lv_table_set_cell_value(table, 0, 0, "#");
    lv_table_set_cell_value(table, 0, 1, "Preset");
    lv_table_set_cell_value(table, 0, 2, "Short Description");
    lv_table_set_cell_value(table, 0, 3, "Author");
    for (uint16_t i = 0; i < preset_list().count; ++i) {
        const UiPresetEntry *preset = &preset_list().entries[i];
        lv_table_set_cell_value_fmt(table, i + 1, 0, "%u", static_cast<unsigned>(i + 1));
        lv_table_set_cell_value(table, i + 1, 1, preset->display_name);
        lv_table_set_cell_value(table, i + 1, 2, preset->description);
        lv_table_set_cell_value(table, i + 1, 3, preset->author);
    }
}

void apply_data_results()
{
    if (s_data_results == nullptr) return;
    DataResult result{};
    while (xQueueReceive(s_data_results, &result, 0) == pdTRUE) {
        const auto &request = result.request;
        const unsigned index = static_cast<unsigned>(request.kind);
        if ((request.kind != DataKind::Page && request.generation != s_data_generation[index].load()) ||
            request.presetSequence != s_knob_preset_sequence) {
            heap_caps_free(result.data);
            continue;
        }
        switch (request.kind) {
        case DataKind::Page:
            if (request.generation == s_data_generation[index].load()) s_page_fetching = false;
            if (result.data != nullptr) {
                auto *controls = static_cast<UiPageControls *>(result.data);
                const int pageIndex = cached_page_index(request.pageId);
                if (pageIndex >= 0) {
                    heap_caps_free(s_cached_pages[pageIndex]);
                    s_cached_pages[pageIndex] = controls;
                    s_page_requested[pageIndex] = true;
                    result.data = nullptr; // PSRAM cache owns the loaded page.
                }
                if (strcmp(request.pageId, s_page_id) == 0) {
                    if (s_page_loading != nullptr) lv_obj_delete(s_page_loading);
                    s_page_loading = nullptr;
                    s_page_view.show(lv_win_get_content(ui.window), *controls, s_page_id);
                    s_page_view.setHidden(!lv_obj_has_flag(ui.presets, LV_OBJ_FLAG_HIDDEN));
                } else if (pageIndex >= 0) {
                    s_page_view.prepare(lv_win_get_content(ui.window), *controls, request.pageId);
                }
            } else if (strcmp(request.pageId, s_page_id) == 0 && s_page_loading != nullptr) lv_label_set_text(s_page_loading, "Could not load the page");
            break;
        case DataKind::Tabs:
            s_tabs_fetching = false;
            heap_caps_free(s_tab_list);
            s_tab_list = static_cast<UiTabList *>(result.data);
            result.data = nullptr; // Keep tab IDs alive for popup button callbacks.
            if (s_tab_list != nullptr) populate_pages();
            else if (s_pages_box != nullptr) {
                lv_obj_t *content = lv_msgbox_get_content(s_pages_box);
                lv_obj_clean(content);
                lv_label_set_text(lv_label_create(content), "Could not load the pages");
            }
            break;
        case DataKind::Presets:
            if (result.data != nullptr) {
                const bool changed = !s_presets_ready || memcmp(&preset_list(), result.data, sizeof(preset_list())) != 0;
                preset_list() = *static_cast<UiPresetList *>(result.data);
                s_presets_ready = true;
                s_presets_loaded_us = esp_timer_get_time();
                if (changed) populate_presets();
            } else if (!s_presets_ready) {
                preset_list().count = 0;
                lv_table_set_cell_value(ui.presets, 0, 0, "Could not load the presets");
            }
            break;
        }
        heap_caps_free(result.data);
    }
}

void action_select_preset(lv_event_t *)
{
    uint32_t row = LV_TABLE_CELL_NONE;
    uint32_t column = LV_TABLE_CELL_NONE;
    lv_table_get_selected_cell(ui.presets, &row, &column);
    (void)column;
    if (row == LV_TABLE_CELL_NONE || row == 0 || row > preset_list().count) return;
    if (ui_synth_load_preset(preset_list().entries[row - 1].file_name)) action_back_to_main(nullptr);
}

// lv_label_set_text() always invalidates (and so re-renders) the label, even for identical
// text - with a dozen status labels refreshed every tick that alone kept taskLVGL busy
// re-drawing unchanged pixels. Only touch a label when its text actually differs.
void set_label_text(lv_obj_t *label, const char *text)
{
    const char *current = lv_label_get_text(label);
    if (current == nullptr || strcmp(current, text) != 0) lv_label_set_text(label, text);
}

__attribute__((format(printf, 2, 3))) void set_label_fmt(lv_obj_t *label, const char *fmt, ...)
{
    char text[96];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    set_label_text(label, text);
}

void update_control_activity(uint32_t presetSequence)
{
    // Bound queue processing so MIDI bursts leave time for touch and rendering.
    // Remaining display notifications stay queued; audio/button processing is independent.
    constexpr int64_t kActivityBudgetUs = 2000;
    const int64_t activityNowUs = esp_timer_get_time();
    KnobActivity activity{};
    for (uint16_t i = 0; i < 512 &&
         (i == 0 || esp_timer_get_time() - activityNowUs < kActivityBudgetUs) &&
         ui_read_knob_activity(&activity); ++i)
    {
        if (activity.presetSequence != presetSequence) continue;
        // Only state changes in this loop; each page card refreshes once afterwards.
        if ((activity.isEnvelope || !s_page_view.apply(activity, true)) && activityNowUs - activity.updatedUs < activity.durationUs())
            s_knob_overlay.update(activity, true);
    }
    s_page_view.tick();
    s_knob_overlay.tick(esp_timer_get_time());
}

void update_runtime_labels()
{
    UiSynthStatus synth{};
    ui_synth_status(&synth);
    if (s_knob_preset_sequence != synth.preset_change_sequence)
    {
        s_knob_overlay.clear();
        clear_page_cache();
        s_knob_preset_sequence = synth.preset_change_sequence;
        if (s_pages_box != nullptr) lv_msgbox_close(s_pages_box);
        show_page(); // same page of the new preset (empty if it has no such page)
        request_data(DataKind::Tabs);
        request_data(DataKind::Presets);
    }
    apply_data_results();
    prefetch_pages();
    dispatch_data_requests();
    update_control_activity(synth.preset_change_sequence);
    set_label_text(ui.midi, synth.midi_name[0] != '\0' ? synth.midi_name : "No MIDI");

    if (synth.preset_name[0] != '\0')
        set_label_fmt(ui.preset, "%u - %s", static_cast<unsigned>(synth.preset_number), synth.preset_name);
    set_label_fmt(ui.voices, "Voices: %u / %u", synth.active_voices, synth.maximum_voices);
    set_label_fmt(ui.underruns, "Underruns: %lu", static_cast<unsigned long>(synth.underruns));
    set_label_fmt(ui.bpm, "%.2f BPM", static_cast<double>(synth.master_clock_bpm));
    lv_bar_set_value(ui.volume, static_cast<int32_t>(synth.master_volume * 100.0f + 0.5f), LV_ANIM_OFF);

    // Refresh CPU labels and bars together, averaging Core 0 over the elapsed interval. Every
    // redraw here measurably delays the audio render on core 1 (one Audio-Overrun per redraw at
    // 500 ms, likely LVGL evicting engine code from the shared L2 cache), so sample once per
    // second and redraw a core only when its value moved by at least kCpuDeadbandPercent.
    constexpr int kCpuDeadbandPercent = 3;
    static int64_t previous_sample_us = 0;
    static uint32_t previous_idle_runtime = 0;
    const int64_t now_us = esp_timer_get_time();
    if (previous_sample_us != 0 && now_us - previous_sample_us < 1000000) return;
    const uint32_t idle_runtime = ulTaskGetIdleRunTimeCounterForCore(App::MAIN_CORE);
    float core0 = 0.0f;
    if (previous_sample_us != 0) {
        core0 = 100.0f * (1.0f - static_cast<float>(idle_runtime - previous_idle_runtime) /
                                   static_cast<float>(now_us - previous_sample_us));
        if (core0 < 0.0f) core0 = 0.0f;
        if (core0 > 100.0f) core0 = 100.0f;
    }
    previous_sample_us = now_us;
    previous_idle_runtime = idle_runtime;

    static int shown_core0 = -100;
    static int shown_core1 = -100;
    const int core0_percent = static_cast<int>(core0 + 0.5f);
    const int core1_percent = static_cast<int>(synth.audio_core_load + 0.5f);
    if (core0_percent - shown_core0 >= kCpuDeadbandPercent || shown_core0 - core0_percent >= kCpuDeadbandPercent) {
        shown_core0 = core0_percent;
        set_label_fmt(ui.core_label[0], "%d %%", core0_percent);
        lv_bar_set_value(ui.core_bar[0], core0_percent, LV_ANIM_OFF);
    }
    if (core1_percent - shown_core1 >= kCpuDeadbandPercent || shown_core1 - core1_percent >= kCpuDeadbandPercent) {
        shown_core1 = core1_percent;
        set_label_fmt(ui.core_label[1], "%d %%", core1_percent);
        lv_bar_set_value(ui.core_bar[1], core1_percent, LV_ANIM_OFF);
    }

    // Heap statistics and network details: every 5 s is plenty (same redraw cost as above).
    static int64_t previous_info_us = 0;
    if (previous_info_us != 0 && now_us - previous_info_us < 5000000) return;
    previous_info_us = now_us;

    // LVGL pool usage for /api/diagnostics/memory - must run on the LVGL task (we are).
    {
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        memorydiag::setLvglStats(static_cast<uint32_t>(mon.total_size),
                                 static_cast<uint32_t>(mon.total_size - mon.free_size),
                                 static_cast<uint32_t>(mon.max_used), mon.frag_pct);
    }

    constexpr size_t mib = 1024 * 1024;
    const unsigned psram_free_tenths = static_cast<unsigned>((heap_caps_get_free_size(MALLOC_CAP_SPIRAM) * 10ULL + mib / 2) / mib);
    const unsigned psram_total_tenths = static_cast<unsigned>((heap_caps_get_total_size(MALLOC_CAP_SPIRAM) * 10ULL + mib / 2) / mib);
    const unsigned sysram_free = static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    const unsigned sysram_total = static_cast<unsigned>(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024);
    set_label_fmt(ui.psram, "PSRAM: %u.%u / %u.%u MB", psram_free_tenths / 10,
                  psram_free_tenths % 10, psram_total_tenths / 10, psram_total_tenths % 10);
    set_label_fmt(ui.sysram, "System: %u / %u KB", sysram_free, sysram_total);

    char ip_address[24] = {};
    ui_network_ip(ip_address, sizeof(ip_address));
    set_label_fmt(ui.ip, "IP: %s", ip_address);
}

// ---- Settings page + Save button ----
lv_obj_t *s_scan_box = nullptr;        // open "WiFi networks" popup
UiWifiScan *s_scan = nullptr;         // PSRAM, allocated with the first scan
bool s_scan_running = false;
int64_t s_settings_status_hold_us = 0; // a transient message stays until then
lv_timer_t *s_save_label_timer = nullptr;

void settings_message(const char *text, int64_t hold_us)
{
    set_label_text(ui.settings_status, text);
    s_settings_status_hold_us = esp_timer_get_time() + hold_us;
}

// The keyboard types into whichever text field was tapped last.
void action_settings_focus(lv_event_t *e)
{
    lv_keyboard_set_textarea(ui.keyboard, static_cast<lv_obj_t *>(lv_event_get_target(e)));
}

// Keyboard "OK": save the network and (re)connect.
void action_settings_apply_wifi(lv_event_t *)
{
    const char *ssid = lv_textarea_get_text(ui.ssid);
    const bool applied = ui_wifi_apply(ssid, lv_textarea_get_text(ui.password));
    settings_message(!applied ? "Could not save the WiFi settings"
                              : ssid[0] != '\0' ? "Saved - connecting..." : "WiFi network removed", 5000000);
    if (applied) lv_textarea_set_text(ui.password, "");
}

void action_settings_pick_network(lv_event_t *e)
{
    const auto index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (s_scan != nullptr && index < s_scan->count) {
        lv_textarea_set_text(ui.ssid, s_scan->networks[index].ssid);
        lv_textarea_set_text(ui.password, "");
        lv_keyboard_set_textarea(ui.keyboard, ui.password);
        settings_message("Enter the password, then press OK on the keyboard", 8000000);
    }
    // Async: this handler runs on a button inside the box being closed.
    if (s_scan_box != nullptr) lv_msgbox_close_async(s_scan_box);
}

void show_scan_results()
{
    if (s_scan_box != nullptr || s_scan == nullptr) return;
    lv_obj_t *box = lv_msgbox_create(nullptr);
    s_scan_box = box;
    lv_obj_add_event_cb(box, [](lv_event_t *) { s_scan_box = nullptr; }, LV_EVENT_DELETE, nullptr);
    lv_obj_set_width(box, popup_width());
    lv_obj_set_style_text_font(lv_msgbox_add_title(box, "WiFi networks"), &lv_font_montserrat_18, 0);
    // Tapping the dimmed backdrop (outside the box) closes the popup.
    lv_obj_add_event_cb(lv_obj_get_parent(box), [](lv_event_t *e) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e))
            lv_msgbox_close(static_cast<lv_obj_t *>(lv_event_get_user_data(e)));
    }, LV_EVENT_CLICKED, box);

    lv_obj_t *content = lv_msgbox_get_content(box);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_t *list = lv_list_create(content);
    lv_obj_set_size(list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(list, popup_list_height(), 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    uint16_t shown = 0;
    for (uint16_t i = 0; i < s_scan->count; ++i) {
        const UiWifiNetwork &network = s_scan->networks[i];
        bool duplicate = network.ssid[0] == '\0'; // hidden networks cannot be picked by name
        for (uint16_t k = 0; k < i && !duplicate; ++k) duplicate = strcmp(s_scan->networks[k].ssid, network.ssid) == 0;
        if (duplicate) continue;
        char text[64];
        snprintf(text, sizeof(text), "%s   %d dBm%s", network.ssid, network.rssi, network.secured ? "" : "  (open)");
        lv_obj_t *button = lv_list_add_button(list, LV_SYMBOL_WIFI, text);
        lv_obj_set_height(button, 56);
        lv_obj_set_style_text_font(button, &lv_font_montserrat_18, 0);
        lv_obj_add_event_cb(button, action_settings_pick_network, LV_EVENT_CLICKED,
                            reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        ++shown;
    }
    if (shown == 0) lv_label_set_text(lv_label_create(content), "No networks found");
}

void action_settings_scan(lv_event_t *)
{
    if (s_scan_running) return;
    if (s_scan == nullptr)
        s_scan = static_cast<UiWifiScan *>(heap_caps_calloc(1, sizeof(UiWifiScan), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_scan == nullptr || !ui_wifi_scan_start()) {
        settings_message("Scan could not be started", 4000000);
        return;
    }
    s_scan_running = true;
    settings_message("Scanning...", 30000000);
}

void action_autosave_changed(lv_event_t *)
{
    ui_autosave_set(lv_obj_has_state(ui.autosave, LV_STATE_CHECKED));
}

void action_open_settings(lv_event_t *)
{
    if (ui_wifi_available()) {
        char ssid[33] = {};
        ui_wifi_configured_ssid(ssid, sizeof(ssid));
        lv_textarea_set_text(ui.ssid, ssid);
        lv_textarea_set_text(ui.password, "");
        lv_keyboard_set_textarea(ui.keyboard, ui.ssid);
    }
    s_settings_status_hold_us = 0;
    lv_screen_load(ui.settings);
}

void action_close_settings(lv_event_t *)
{
    if (s_scan_box != nullptr) lv_msgbox_close(s_scan_box);
    lv_screen_load(ui.main);
}

// Save button on the main screen: one explicit save of the Knob/Button changes; the button
// text confirms for a moment what happened.
void action_save_parameters(lv_event_t *)
{
    lv_label_set_text(lv_obj_get_child(ui.save, 0), ui_save_parameters() ? "Saved" : "No changes");
    if (s_save_label_timer != nullptr) lv_timer_delete(s_save_label_timer);
    s_save_label_timer = lv_timer_create([](lv_timer_t *) {
        lv_label_set_text(lv_obj_get_child(ui.save, 0), "Save Parameter");
        s_save_label_timer = nullptr; // one-shot: LVGL deletes it after this call
    }, 1500, nullptr);
    lv_timer_set_repeat_count(s_save_label_timer, 1);
}

// Only while the settings page is shown: follow the Autosave setting (it can change in the
// web UI too), collect a finished scan, refresh the connection status line.
void settings_tick()
{
    if (lv_screen_active() != ui.settings) return;
    const bool autosave = ui_autosave_get();
    if (lv_obj_has_state(ui.autosave, LV_STATE_CHECKED) != autosave)
        lv_obj_set_state(ui.autosave, LV_STATE_CHECKED, autosave);
    if (!ui_wifi_available()) return;

    if (s_scan_running) {
        const int state = ui_wifi_scan_poll(s_scan);
        if (state == 0) return;
        s_scan_running = false;
        if (state < 0) {
            settings_message("Scan failed", 4000000);
        } else {
            s_settings_status_hold_us = 0;
            show_scan_results();
        }
    }
    static int64_t previous_status_us = 0;
    const int64_t now_us = esp_timer_get_time();
    if (now_us < s_settings_status_hold_us || now_us - previous_status_us < 2000000) return;
    previous_status_us = now_us;
    char status[72] = {};
    ui_wifi_status(status, sizeof(status));
    set_label_text(ui.settings_status, status);
}

void timer_callback(lv_timer_t *)
{
    update_runtime_labels();
    settings_tick();
}

// ---- Screens, built from the display resolution ----

// Dark bar with a black separator line, as header (line below) or status bar (line above).
void bar_look(lv_obj_t *bar, lv_border_side_t separator)
{
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x1c1f24), 0);
    lv_obj_set_style_bg_grad_color(bar, lv_color_hex(0x121417), 0);
    lv_obj_set_style_bg_grad_dir(bar, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, separator, 0);
    lv_obj_set_style_border_color(bar, lv_color_black(), 0);
    lv_obj_set_style_border_width(bar, 2, 0);
    lv_obj_set_style_pad_hor(bar, 6, 0);
    lv_obj_set_style_pad_ver(bar, 2, 0);
}

lv_obj_t *side_button(lv_obj_t *sidebar, const char *text, lv_event_cb_t action, int32_t gap_above = 0)
{
    lv_obj_t *button = ui_button(sidebar, text, &lv_font_montserrat_16);
    lv_obj_set_size(button, LV_PCT(100), kSideButtonHeight);
    lv_obj_set_style_margin_top(button, gap_above, 0);
    lv_obj_add_event_cb(button, action, LV_EVENT_CLICKED, nullptr);
    return button;
}

lv_obj_t *status_column(lv_obj_t *status, int32_t width)
{
    lv_obj_t *column = ui_flex(status, LV_FLEX_FLOW_COLUMN, 2, LV_FLEX_ALIGN_START);
    lv_obj_set_size(column, width, LV_SIZE_CONTENT);
    return column;
}

// Two status texts above each other.
void status_pair(lv_obj_t *status, int32_t width, lv_text_align_t align, lv_obj_t *&top, lv_obj_t *&bottom)
{
    lv_obj_t *column = status_column(status, width);
    top = ui_line(column, &lv_font_montserrat_12, width, align);
    bottom = ui_line(column, &lv_font_montserrat_12, width, align);
}

lv_obj_t *status_row(lv_obj_t *column)
{
    return ui_flex(column, LV_FLEX_FLOW_ROW, 8);
}

lv_obj_t *status_meter(lv_obj_t *row, int32_t width)
{
    lv_obj_t *meter = lv_bar_create(row);
    lv_obj_set_size(meter, width, 7);
    return meter;
}

// The first row of the preset table is its heading.
void draw_preset_heading(lv_event_t *e)
{
    lv_draw_task_t *task = lv_event_get_draw_task(e);
    const auto *base = static_cast<lv_draw_dsc_base_t *>(lv_draw_task_get_draw_dsc(task));
    if (base->part != LV_PART_ITEMS || base->id1 != 0) return;
    if (lv_draw_fill_dsc_t *fill = lv_draw_task_get_fill_dsc(task)) fill->color = UI_C_RAISED;
    if (lv_draw_label_dsc_t *label = lv_draw_task_get_label_dsc(task)) label->color = UI_C_DIM;
}

void build_main_screen()
{
    const int32_t middle_height = ui.height - kHeaderHeight - kStatusHeight;
    ui.main = lv_obj_create(nullptr);
    ui_screen_style(ui.main);

    // Header: preset display (a tap opens the preset list) | product name, right-aligned.
    lv_obj_t *header = ui_flex(ui.main, LV_FLEX_FLOW_ROW, 10);
    lv_obj_set_size(header, ui.width, kHeaderHeight);
    bar_look(header, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *lcd = ui_lcd(header);
    lv_obj_set_height(lcd, LV_PCT(100));
    lv_obj_set_flex_grow(lcd, 1);
    lv_obj_add_flag(lcd, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(lcd, action_open_preset_list, LV_EVENT_CLICKED, nullptr);
    ui.preset = ui_line(lcd, &lv_font_montserrat_28, LV_PCT(100));
    lv_label_set_long_mode(ui.preset, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(ui.preset, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *brand = ui_label(header, "ESPRESSYNTH " FIRMWARE_VERSION, &lv_font_montserrat_24);
    lv_obj_set_style_text_color(brand, UI_C_ACCENT, 0);
    lv_obj_set_style_text_letter_space(brand, 2, 0);

    // Sidebar at the right edge: the preset/settings buttons from the top, Pages at the bottom.
    lv_obj_t *sidebar = ui_flex(ui.main, LV_FLEX_FLOW_COLUMN, 4);
    lv_obj_set_pos(sidebar, ui.width - kSidebarWidth, kHeaderHeight);
    lv_obj_set_size(sidebar, kSidebarWidth, middle_height);
    lv_obj_set_style_pad_all(sidebar, 4, 0);
    side_button(sidebar, "Next Preset", action_next_preset);
    side_button(sidebar, "Previous Preset", action_previous_preset);
    side_button(sidebar, "Settings", action_open_settings, 8);
    ui.save = side_button(sidebar, "Save Parameter", action_save_parameters, 22);
    lv_obj_set_flex_grow(ui_box(sidebar), 1);
    side_button(sidebar, "Pages", action_open_pages);

    // Content window: the page controls, or (with its title bar) the preset list.
    ui.window = lv_win_create(ui.main);
    lv_obj_set_pos(ui.window, 0, kHeaderHeight);
    lv_obj_set_size(ui.window, ui.width - kSidebarWidth, middle_height);
    lv_obj_set_style_bg_opa(ui.window, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(ui.window, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(ui.window, UI_C_LINE, 0);
    lv_obj_set_style_border_width(ui.window, 1, 0);
    lv_obj_t *title_bar = lv_win_get_header(ui.window);
    lv_obj_set_height(title_bar, kTitleBarHeight);
    lv_obj_set_style_bg_color(title_bar, lv_color_hex(0x1c1f24), 0);
    lv_obj_t *back = lv_win_add_button(ui.window, LV_SYMBOL_LEFT, kBackButtonWidth);
    lv_obj_set_style_text_font(back, &lv_font_montserrat_30, 0);
    lv_obj_add_event_cb(back, action_back_to_main, LV_EVENT_CLICKED, nullptr);
    lv_obj_set_style_text_font(lv_win_add_title(ui.window, "Presets"), &lv_font_montserrat_30, 0);
    lv_obj_t *content = lv_win_get_content(ui.window);
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    ui.presets = lv_table_create(content);
    lv_obj_set_size(ui.presets, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_text_font(ui.presets, &lv_font_montserrat_16, 0);
    lv_obj_add_flag(ui.presets, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    lv_obj_add_event_cb(ui.presets, draw_preset_heading, LV_EVENT_DRAW_TASK_ADDED, nullptr);
    lv_obj_add_event_cb(ui.presets, action_select_preset, LV_EVENT_VALUE_CHANGED, nullptr);

    // Status bar: info blocks packed from the left, PANIC at the right edge.
    lv_obj_t *status = ui_flex(ui.main, LV_FLEX_FLOW_ROW, 6);
    lv_obj_set_pos(status, 0, ui.height - kStatusHeight);
    lv_obj_set_size(status, ui.width, kStatusHeight);
    bar_look(status, LV_BORDER_SIDE_TOP);
    lv_obj_t *tempo = status_column(status, 104);
    ui.bpm = ui_line(tempo, &lv_font_montserrat_12, 104);
    lv_obj_t *volume = status_row(tempo);
    ui_label(volume, "Vol:", &lv_font_montserrat_12);
    ui.volume = status_meter(volume, 70);
    status_pair(status, 110, LV_TEXT_ALIGN_LEFT, ui.midi, ui.ip);
    status_pair(status, 100, LV_TEXT_ALIGN_RIGHT, ui.voices, ui.underruns);
    status_pair(status, 140, LV_TEXT_ALIGN_RIGHT, ui.psram, ui.sysram);
    lv_obj_t *cores = status_column(status, LV_SIZE_CONTENT);
    for (int core = 0; core < 2; ++core) {
        lv_obj_t *row = status_row(cores);
        ui.core_label[core] = ui_line(row, &lv_font_montserrat_12, 53, LV_TEXT_ALIGN_RIGHT);
        ui.core_bar[core] = status_meter(row, 52);
    }
    lv_obj_set_flex_grow(ui_box(status), 1);
    lv_obj_t *panic = ui_button(status, "PANIC!", &lv_font_montserrat_18);
    lv_obj_set_size(panic, 160, LV_PCT(100));
    lv_obj_set_style_bg_color(panic, UI_C_PANIC, 0);
    lv_obj_set_style_bg_grad_dir(panic, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_border_color(panic, lv_color_hex(0x7a1010), 0);
    lv_obj_set_style_radius(panic, 2, 0);
    lv_obj_add_event_cb(panic, action_panic, LV_EVENT_CLICKED, nullptr);
}

// One settings line: right-aligned caption, then whatever the caller adds.
lv_obj_t *settings_row(lv_obj_t *body, const char *caption)
{
    lv_obj_t *row = ui_flex(body, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t *label = ui_label(row, caption, &lv_font_montserrat_24);
    lv_obj_set_width(label, 150);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
    return row;
}

lv_obj_t *settings_field(lv_obj_t *row, uint32_t max_length, const char *placeholder)
{
    lv_obj_t *field = lv_textarea_create(row);
    lv_obj_set_flex_grow(field, 1);
    lv_textarea_set_one_line(field, true);
    lv_textarea_set_max_length(field, max_length);
    lv_textarea_set_placeholder_text(field, placeholder);
    lv_obj_set_style_text_font(field, &lv_font_montserrat_18, 0);
    lv_obj_add_event_cb(field, action_settings_focus, LV_EVENT_FOCUSED, nullptr);
    lv_obj_add_event_cb(field, action_settings_focus, LV_EVENT_CLICKED, nullptr);
    return field;
}

void build_settings_screen()
{
    constexpr int32_t kScanWidth = 91;
    const int32_t keyboard_height = ui.height * 46 / 100;
    ui.settings = lv_obj_create(nullptr);
    ui_screen_style(ui.settings);

    lv_obj_t *title_bar = ui_flex(ui.settings, LV_FLEX_FLOW_ROW, 12);
    lv_obj_set_size(title_bar, ui.width, kTitleBarHeight);
    bar_look(title_bar, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *back = ui_button(title_bar, LV_SYMBOL_LEFT, &lv_font_montserrat_30);
    lv_obj_set_size(back, kBackButtonWidth, LV_PCT(100));
    lv_obj_add_event_cb(back, action_close_settings, LV_EVENT_CLICKED, nullptr);
    ui_label(title_bar, "Settings", &lv_font_montserrat_36);

    lv_obj_t *body = ui_flex(ui.settings, LV_FLEX_FLOW_COLUMN, 8, LV_FLEX_ALIGN_START);
    lv_obj_set_pos(body, 0, kTitleBarHeight);
    lv_obj_set_size(body, ui.width, ui.height - kTitleBarHeight - keyboard_height);
    lv_obj_set_style_pad_all(body, 12, 0);

    lv_obj_t *autosave = settings_row(body, "Autosave:");
    ui.autosave = lv_switch_create(autosave);
    lv_obj_set_size(ui.autosave, 60, 30);
    lv_obj_add_event_cb(ui.autosave, action_autosave_changed, LV_EVENT_VALUE_CHANGED, nullptr);
    ui.settings_status = ui_line(autosave, &lv_font_montserrat_18, 0); // Wi-Fi state and messages
    lv_label_set_long_mode(ui.settings_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(ui.settings_status, 1);

    lv_obj_t *network = settings_row(body, "SSID:");
    ui.ssid = settings_field(network, 32, "Network name");
    lv_obj_t *scan = ui_button(network, "Scan", &lv_font_montserrat_16);
    lv_obj_set_size(scan, kScanWidth, 44);
    lv_obj_add_event_cb(scan, action_settings_scan, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *secret = settings_row(body, "Password:");
    ui.password = settings_field(secret, 64, "Password (empty = keep / open network)");
    lv_textarea_set_password_mode(ui.password, true);
    lv_obj_set_size(ui_box(secret), kScanWidth, 1); // both fields end at the Scan button

    ui.keyboard = lv_keyboard_create(ui.settings); // anchors itself to the bottom edge
    lv_obj_set_size(ui.keyboard, ui.width, keyboard_height);
    lv_obj_set_style_text_font(ui.keyboard, &lv_font_montserrat_18, 0);
    lv_keyboard_set_textarea(ui.keyboard, ui.ssid);
    lv_obj_add_event_cb(ui.keyboard, action_settings_apply_wifi, LV_EVENT_READY, nullptr);

    if (!ui_wifi_available()) // no Wi-Fi in this firmware: only the Autosave switch remains
        for (lv_obj_t *obj : {network, secret, ui.keyboard}) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

} // namespace

namespace Feature::TouchUI {

void init()
{
    s_data_requests = xQueueCreate(3, sizeof(DataRequest));
    s_data_results = xQueueCreate(3, sizeof(DataResult));
    if (s_data_requests == nullptr || s_data_results == nullptr ||
        xTaskCreatePinnedToCore(data_worker, "uiStorage", 6 * 1024, nullptr, 2, nullptr, App::MAIN_CORE) != pdPASS) {
        if (s_data_requests != nullptr) vQueueDelete(s_data_requests);
        if (s_data_results != nullptr) vQueueDelete(s_data_results);
        s_data_requests = s_data_results = nullptr;
        ESP_LOGE("TouchUI", "Could not start display storage worker");
    }
    lv_display_t *display = lv_display_get_default();
    ui.width = lv_display_get_horizontal_resolution(display);
    ui.height = lv_display_get_vertical_resolution(display);
    ui_theme_init(display);
    build_main_screen();
    build_settings_screen();
    lv_screen_load(ui.main);
    s_knob_overlay.warmup();
    action_back_to_main(nullptr);
    // Populate caches while the startup splash is still visible.
    s_timer = lv_timer_create(timer_callback, 33, nullptr);
}

void show_preset_list()
{
    lv_obj_t *table = ui.presets;
    if (!s_presets_ready) {
        lv_table_set_row_count(table, 1);
        lv_table_set_column_count(table, 1);
        lv_table_set_column_width(table, 0, content_width());
        lv_table_set_cell_value(table, 0, 0, request_data(DataKind::Presets) ? "Loading presets..." : "Could not load the presets");
    } else if (esp_timer_get_time() - s_presets_loaded_us > 5000000) {
        request_data(DataKind::Presets); // Refresh stale metadata without hiding cached rows.
    }
    lv_obj_clear_flag(lv_win_get_header(ui.window), LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(table, LV_OBJ_FLAG_HIDDEN);
    s_page_view.setHidden(true);
    if (s_page_loading != nullptr) lv_obj_add_flag(s_page_loading, LV_OBJ_FLAG_HIDDEN);
}

void start()
{
    if (s_timer != nullptr) return;
    update_runtime_labels();
    s_timer = lv_timer_create(timer_callback, 33, nullptr);
}

} // namespace Feature::TouchUI
