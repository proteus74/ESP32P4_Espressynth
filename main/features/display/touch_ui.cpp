#include "touch_ui.hpp"

#include "app_core.hpp"
#include "version.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "src/widgets/table/lv_table_private.h" // row heights
#include "MemoryDiagnostics.h"
#include "KnobActivityOverlay.h"
#include "PageControlsView.h"
#include "PlayPage.h"
#include "features/io/i2c_device_registry.h"

#include <algorithm>
#include <cstdarg>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <strings.h>

// The touch UI is built here at start-up from the display resolution - one layout for every
// panel from 800x480 up. Element sizes are fixed pixels (those of the former 800x480 EEZ
// Studio layout, kept for reference in eezstudio/); what is anchored to the right or bottom
// edge stays there, and the content window takes whatever room a larger panel adds.
namespace {

constexpr int32_t kHeaderHeight = 44;
constexpr int32_t kStatusHeight = 40;
constexpr int32_t kSidebarWidth = 184;
constexpr int32_t kSideButtonHeight = 72;
constexpr int32_t kTitleBarHeight = 56; // preset list and settings title bars
constexpr int32_t kBackButtonWidth = 150;

struct Ui {
    int32_t width, height;      // display resolution
    lv_obj_t *main, *settings;  // the two screens
    lv_obj_t *preset, *page;    // header display: preset number and name | name of the page shown
    lv_obj_t *window, *presets; // content window and the preset table inside it
    lv_obj_t *search, *search_keys; // filter of the preset table and its keyboard
    lv_obj_t *name_page, *name_heading, *name_title, *name_field, *name_message, *name_keys; // enter a preset name
    lv_obj_t *save;             // saves the Knob/Button changes
    lv_obj_t *play;             // sidebar button of the play page
    lv_obj_t *transport;        // Play/Stop
    lv_obj_t *panic, *show_panic; // sidebar button and the switch on the settings page that hides it
    lv_obj_t *crash, *hotspot, *access, *record; // buttons on the settings page
    lv_obj_t *battery; // status bar
    lv_obj_t *display_page, *brightness, *brightness_value, *dim_after;
    lv_obj_t *bpm, *volume_label, *volume, *midi, *ip, *voices, *underruns, *psram, *sysram;
    lv_obj_t *core_label[2], *core_bar[2];
    lv_obj_t *autosave, *wifi, *wifi_status, *midi_page, *clock_page, *panel_page, *panel_topic, *ssid, *password, *keyboard;
} ui{};

int32_t content_width() { return ui.width - kSidebarWidth - 1; } // window minus its right frame line
int32_t content_height() { return ui.height - kHeaderHeight - kStatusHeight; }
int32_t popup_width() { return std::min<int32_t>(560, ui.width - 40); }
int32_t popup_list_height() { return ui.height - 100; }

lv_timer_t *s_timer = nullptr;
// PSRAM, allocated on first use: only the preset table reads it.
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
uint32_t s_shown_layout_sequence = 0;
UiPageControls *s_cached_pages[UI_TAB_CAPACITY] = {};
bool s_page_requested[UI_TAB_CAPACITY] = {};
bool s_page_fetching = false, s_tabs_fetching = false, s_presets_ready = false;
uint16_t s_preset_rows[UI_PRESET_CAPACITY]; // entry shown in each row of the table (below the heading)
uint16_t s_preset_row_count = 0;
int s_loaded_preset = -1;                   // entry of the loaded preset
char s_reveal_preset[64] = {};              // to be scrolled to with the next preset list, "" = none
bool s_reveal_loaded = false;               // the same for the loaded preset
lv_obj_t *s_preset_box = nullptr;           // open menu, question or message about a preset
UiPresetRequest s_file_request{};           // belongs to the storage worker while s_file_busy
bool s_file_busy = false;
bool s_naming_rename = false;               // the name page renames s_naming_preset, or saves as
char s_naming_preset[64] = {};
int s_naming_pad = -1;                      // the name page names this pad instead
PlayPage s_play_page;
bool s_presets_open = false, s_play_open = false; // in place of the page; the presets cover the play page
std::atomic<PlayPage::Settings *> s_play_to_store{nullptr}; // for the storage worker, which frees it

int cached_page_index(const char *pageId)
{
    if (s_tab_list != nullptr)
        for (uint16_t i = 0; i < s_tab_list->count; ++i)
            if (strcmp(s_tab_list->ids[i], pageId) == 0) return i;
    return -1;
}

void clear_pages()
{
    s_page_view.clear();
    for (auto *&page : s_cached_pages) {
        heap_caps_free(page);
        page = nullptr;
    }
    memset(s_page_requested, 0, sizeof(s_page_requested));
    s_page_fetching = false;
}

void clear_page_cache()
{
    clear_pages();
    heap_caps_free(s_tab_list);
    s_tab_list = nullptr;
    s_tabs_fetching = false;
}

enum class DataKind : uint8_t { Page, Tabs, Presets, File, PlaySettings, Battery };
constexpr unsigned kDataKinds = 6;
struct DataRequest {
    DataKind kind;
    uint32_t generation;
    uint32_t presetSequence;
    uint32_t layoutSequence;
    char pageId[sizeof(s_page_id)];
};
struct DataResult {
    DataRequest request;
    void *data;
};
QueueHandle_t s_data_requests = nullptr, s_data_results = nullptr;
std::atomic<int> s_battery{-1}; // percent, +kBatteryCharging; -1 = no battery. Written by the worker (I2C)
constexpr int kBatteryCharging = 256;
std::atomic<uint32_t> s_data_generation[kDataKinds]{};
DataRequest s_pending_data[kDataKinds]{};
bool s_data_pending[kDataKinds]{};

// UI owns pending requests. Queue writes never block LVGL; newer selections replace
// requests not yet sent. The worker only owns file I/O and its result allocation.
bool request_data(DataKind kind, const char *pageId = nullptr)
{
    if (s_data_requests == nullptr) return false;
    const unsigned index = static_cast<unsigned>(kind);
    auto &request = s_pending_data[index];
    request = {kind, ++s_data_generation[index], s_knob_preset_sequence, s_shown_layout_sequence, {}};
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
    for (unsigned i = 0; i < kDataKinds; ++i)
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
        if (request.kind == DataKind::File) {
            ui_preset_action(&s_file_request);
            const DataResult done{request, nullptr};
            xQueueSend(s_data_results, &done, portMAX_DELAY);
            continue;
        }
        if (request.kind == DataKind::PlaySettings) {
            if (auto *settings = s_play_to_store.exchange(nullptr))
                ui_play_settings_store(reinterpret_cast<char *>(settings), sizeof(*settings));
            continue;
        }
        if (request.kind == DataKind::Battery) {
            UiBattery battery{};
            s_battery = ui_battery_read(&battery) ? battery.percent + (battery.charging ? kBatteryCharging : 0) : -1;
            continue;
        }
        const size_t size = request.kind == DataKind::Page ? sizeof(UiPageControls)
                          : request.kind == DataKind::Tabs ? sizeof(UiTabList) : sizeof(UiPresetList);
        void *data = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        bool loaded = false;
        if (data != nullptr) {
            switch (request.kind) {
            case DataKind::Page: loaded = ui_list_page_controls(request.pageId, static_cast<UiPageControls *>(data)); break;
            case DataKind::Tabs: loaded = ui_list_tabs(static_cast<UiTabList *>(data)); break;
            case DataKind::Presets: loaded = ui_list_presets(static_cast<UiPresetList *>(data)); break;
            default: break;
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

void release_notes() { NoteInput::get().locked([](NotePlayer &player) { player.releaseAll(); }); }

void action_transport(lv_event_t *) { ui_transport_run(!lv_obj_has_state(ui.transport, LV_STATE_CHECKED)); }

void action_panic(lv_event_t *)
{
    release_notes();
    ui_synth_panic();
}
void action_next_preset(lv_event_t *) { ui_synth_step_preset(1); }
void action_previous_preset(lv_event_t *) { ui_synth_step_preset(-1); }

void action_open_preset_list(lv_event_t *)
{
    Feature::TouchUI::show_preset_list();
}

void hide_search_keys()
{
    if (lv_obj_has_flag(ui.search_keys, LV_OBJ_FLAG_HIDDEN)) return;
    const UiStripRedraw strips(ui.window);
    lv_obj_add_flag(ui.search_keys, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_state(ui.search, LV_STATE_FOCUSED);
}

// The page, or what is open in its place.
void show_window_content()
{
    const UiStripRedraw strips(ui.window);
    const bool page = !s_presets_open && !s_play_open;
    lv_obj_set_flag(lv_win_get_header(ui.window), LV_OBJ_FLAG_HIDDEN, !s_presets_open);
    lv_obj_set_flag(ui.presets, LV_OBJ_FLAG_HIDDEN, !s_presets_open);
    s_play_page.setHidden(s_presets_open || !s_play_open);
    s_page_view.setHidden(!page);
    if (s_page_loading != nullptr) lv_obj_set_flag(s_page_loading, LV_OBJ_FLAG_HIDDEN, !page);
    lv_obj_set_state(ui.play, LV_STATE_CHECKED, s_play_open && !s_presets_open);
}

// Closes the preset list.
void action_back_to_main(lv_event_t *)
{
    hide_search_keys();
    s_presets_open = false;
    show_window_content();
}

void action_toggle_play(lv_event_t *)
{
    hide_search_keys();
    s_play_open = s_presets_open || !s_play_open;
    s_presets_open = false;
    show_window_content();
}

// (Re)builds the controls of s_page_id in the content window from the active preset.
void show_page()
{
    if (s_page_id[0] == '\0') return;
    const UiStripRedraw strips(ui.window);
    const int index = cached_page_index(s_page_id);
    if (index >= 0 && s_cached_pages[index] != nullptr) {
        if (s_page_loading != nullptr) lv_obj_delete(s_page_loading);
        s_page_loading = nullptr;
        s_page_view.show(lv_win_get_content(ui.window), *s_cached_pages[index], s_page_id);
        s_page_view.setHidden(s_presets_open || s_play_open);
        return;
    }
    // Old controls must not send parameters to a newly selected preset while loading.
    s_page_view.setHidden(true);
    if (s_page_loading == nullptr)
        s_page_loading = lv_label_create(lv_win_get_content(ui.window));
    lv_label_set_text(s_page_loading, request_data(DataKind::Page) ? "Loading page..." : "Could not load the page");
    lv_obj_set_flag(s_page_loading, LV_OBJ_FLAG_HIDDEN, s_presets_open || s_play_open);
}

std::atomic<int> s_page_step{0}; // from a panel element, see ui_step_page()

void step_page_tick()
{
    const int step = s_page_step.exchange(0);
    if (step == 0 || s_tab_list == nullptr || s_tab_list->count == 0 || lv_screen_active() != ui.main) return;
    const int count = s_tab_list->count;
    const int index = std::max(cached_page_index(s_page_id), 0);
    snprintf(s_page_id, sizeof(s_page_id), "%s", s_tab_list->ids[((index + step) % count + count) % count]);
    s_play_open = false;
    if (s_pages_box != nullptr) ui_popup_close(s_pages_box);
    action_back_to_main(nullptr);
    show_page();
}

// Navigation button of a page layout. Its target page may have been deleted since.
void navigate_to_page(const char *page_id)
{
    if (cached_page_index(page_id) < 0) return;
    snprintf(s_page_id, sizeof(s_page_id), "%s", page_id);
    show_page();
}

void action_select_page(lv_event_t *e)
{
    const auto index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (s_tab_list == nullptr || index >= s_tab_list->count) return;
    snprintf(s_page_id, sizeof(s_page_id), "%s", s_tab_list->ids[index]);
    s_play_open = false;
    action_back_to_main(nullptr); // the preset list would cover the page
    show_page();
    // Async: this handler runs on a button inside the box being closed.
    if (s_pages_box != nullptr) ui_popup_close_async(s_pages_box);
}

void populate_pages();

// To be filled and then shown with ui_popup_show().
lv_obj_t *create_popup(const char *title, bool close_button = false)
{
    lv_obj_t *box = ui_popup(title, close_button);
    lv_obj_set_width(box, popup_width());
    return box;
}

// The same as the web UI's Info dialog.
void action_open_info(lv_event_t *)
{
    lv_obj_t *box = create_popup("Info", true);
    lv_obj_t *content = lv_msgbox_get_content(box);
    lv_obj_t *head = ui_flex(content, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(head, LV_PCT(100), LV_SIZE_CONTENT);
    const auto field = [](lv_obj_t *parent, const char *caption, const char *value) {
        lv_obj_set_style_text_color(ui_label(parent, caption, &lv_font_montserrat_16), UI_C_DIM, 0);
        lv_obj_set_style_margin_bottom(ui_label(parent, value, &lv_font_montserrat_18), 10, 0);
    };
    lv_obj_t *versions = ui_flex(head, LV_FLEX_FLOW_COLUMN, 2, LV_FLEX_ALIGN_START);
    lv_obj_set_height(versions, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(versions, 1);
    field(versions, "Version", FIRMWARE_VERSION);
    field(versions, "Git Commit", esp_app_get_description()->version);
    char address[72];
    ui_network_address(address, sizeof(address));
    if (address[0] != '\0') field(versions, "Address in the network", address);
    lv_obj_t *logo = lv_image_create(head);
    lv_image_set_src(logo, "S:/www/static/img/jolabi-logo.png"); // stays empty without web files
    lv_obj_set_size(logo, 175, 70);                              // half the size of the file
    lv_image_set_inner_align(logo, LV_IMAGE_ALIGN_CONTAIN);

    char devices[Feature::IO::MAX_DETECTED_I2C_DEVICES * 36] = "None found";
    size_t length = 0;
    Feature::IO::DetectedI2CDevice device;
    for (size_t i = 0; length < sizeof(devices) && Feature::IO::I2CDeviceRegistry::get(i, device); ++i)
        length += snprintf(devices + length, sizeof(devices) - length, "%s%s - I2C%u @ 0x%02X", i == 0 ? "" : ", ", device.name,
                           static_cast<unsigned>(device.bus_port), static_cast<unsigned>(device.address));
    field(content, "Detected I2C Devices", devices);
    lv_obj_set_width(lv_obj_get_child(content, -1), LV_PCT(100)); // long lists wrap
    ui_popup_show(box);
}

void action_open_pages(lv_event_t *)
{
    if (s_pages_box != nullptr) return;
    lv_obj_t *box = create_popup("Pages");
    s_pages_box = box;
    lv_obj_add_event_cb(box, [](lv_event_t *) { s_pages_box = nullptr; }, LV_EVENT_DELETE, nullptr);

    lv_obj_t *content = lv_msgbox_get_content(box);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    if (s_tab_list != nullptr) populate_pages();
    else lv_label_set_text(lv_label_create(content), (s_tabs_fetching || request_data(DataKind::Tabs)) ? "Loading pages..." : "Could not load the pages");
    ui_popup_show(box);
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
        lv_obj_set_flex_align(button, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_text_font(button, &lv_font_montserrat_18, 0);
        lv_obj_add_event_cb(button, action_select_page, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
    }
}

constexpr uint32_t kPresetMenuColumn = 4;

const char *preset_label(const UiPresetEntry &preset)
{
    return preset.file_name[0] != '\0' ? preset.file_name : ui_safe_start() ? "Safe start" : "Current";
}

// Fills the table with the presets that match the search field.
void populate_presets()
{
    const char *wanted = lv_textarea_get_text(ui.search);
    const auto matches = [wanted](const char *text) { return strcasestr(text, wanted) != nullptr; };
    const UiPresetList &list = preset_list();
    s_preset_row_count = 0;
    for (uint16_t i = 0; i < list.count; ++i) {
        const UiPresetEntry &preset = list.entries[i];
        if (matches(preset_label(preset)) || matches(preset.description) || matches(preset.author))
            s_preset_rows[s_preset_row_count++] = i;
    }

    lv_obj_t *table = ui.presets;
    const UiStripRedraw strips(ui.window);
    const bool hint = s_preset_row_count == 0 || list.omitted != 0;
    lv_table_set_row_count(table, s_preset_row_count + 1 + (hint ? 1 : 0));
    lv_table_set_column_count(table, kPresetMenuColumn + 1);
    // "#" and the menu fixed, the rest shares the window width: no horizontal scrolling, long
    // texts wrap.
    constexpr int32_t kNumberWidth = 55, kMenuWidth = 72;
    const int32_t rest = content_width() - kNumberWidth - kMenuWidth;
    lv_table_set_column_width(table, 0, kNumberWidth);
    lv_table_set_column_width(table, 1, rest * 32 / 100);
    lv_table_set_column_width(table, 2, rest * 44 / 100);
    lv_table_set_column_width(table, 3, rest - rest * 32 / 100 - rest * 44 / 100);
    lv_table_set_column_width(table, kPresetMenuColumn, kMenuWidth);
    lv_table_set_cell_value(table, 0, 0, "#");
    lv_table_set_cell_value(table, 0, 1, "Preset");
    lv_table_set_cell_value(table, 0, 2, "Short Description");
    lv_table_set_cell_value(table, 0, 3, "Author");
    lv_table_set_cell_value(table, 0, kPresetMenuColumn, "");
    for (uint16_t row = 1; row <= s_preset_row_count; ++row) {
        const uint16_t index = s_preset_rows[row - 1];
        const UiPresetEntry &preset = list.entries[index];
        lv_table_set_cell_value_fmt(table, row, 0, "%u", static_cast<unsigned>(index + 1));
        const int program = preset.file_name[0] != '\0' ? ui_preset_program(preset.file_name) : 0;
        if (program != 0) lv_table_set_cell_value_fmt(table, row, 1, "%s  " LV_SYMBOL_BULLET " PC %d", preset_label(preset), program);
        else lv_table_set_cell_value(table, row, 1, preset_label(preset));
        lv_table_set_cell_value(table, row, 2, preset.description);
        lv_table_set_cell_value(table, row, 3, preset.author);
        lv_table_set_cell_value(table, row, kPresetMenuColumn, LV_SYMBOL_BULLET LV_SYMBOL_BULLET LV_SYMBOL_BULLET);
    }
    if (hint) {
        const uint16_t row = s_preset_row_count + 1;
        for (uint16_t column = 0; column <= kPresetMenuColumn; ++column) lv_table_set_cell_value(table, row, column, "");
        if (list.omitted != 0) lv_table_set_cell_value_fmt(table, row, 2, "%u more presets are not shown", list.omitted);
        else lv_table_set_cell_value(table, row, 2, "No preset matches");
    }
}

void reveal_preset_row(uint16_t row)
{
    lv_obj_update_layout(ui.presets);
    const auto *table = reinterpret_cast<const lv_table_t *>(ui.presets);
    int32_t top = 0;
    for (uint32_t i = 0; i < row && i < table->row_cnt; ++i) top += table->row_h[i];
    lv_obj_scroll_to_y(ui.presets, std::max<int32_t>(0, top - lv_obj_get_height(ui.presets) / 3), LV_ANIM_OFF);
}

// Scrolls to the preset asked for, as soon as the list has it.
void reveal_preset()
{
    if (!s_presets_ready || (!s_reveal_loaded && s_reveal_preset[0] == '\0')) return;
    for (uint16_t i = 0; i < s_preset_row_count; ++i) {
        const uint16_t index = s_preset_rows[i];
        if (s_reveal_preset[0] != '\0' ? strcmp(preset_list().entries[index].file_name, s_reveal_preset) != 0
                                       : index != s_loaded_preset)
            continue;
        s_reveal_preset[0] = '\0';
        s_reveal_loaded = false;
        reveal_preset_row(i + 1);
        return;
    }
}

void action_search_changed(lv_event_t *)
{
    if (!s_presets_ready) return;
    populate_presets();
    lv_obj_scroll_to_y(ui.presets, 0, LV_ANIM_OFF);
}

void action_search_tapped(lv_event_t *)
{
    if (!lv_obj_has_flag(ui.search_keys, LV_OBJ_FLAG_HIDDEN)) return;
    const UiStripRedraw strips(ui.window);
    lv_keyboard_set_mode(ui.search_keys, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_remove_flag(ui.search_keys, LV_OBJ_FLAG_HIDDEN);
}

// ---- Preset files: row menu, questions, name page ----

const char *preset_error(UiPresetResult result)
{
    switch (result) {
    case UI_PRESET_INVALID_NAME: return "This name is not possible. / \\ \" and a dot at the start are not allowed.";
    case UI_PRESET_NOT_FOUND: return "The preset does not exist any more.";
    case UI_PRESET_NAME_TAKEN: return "There already is a preset with this name.";
    case UI_PRESET_STORAGE_FULL: return "The storage is full. Delete something first.";
    default: return "The preset could not be written.";
    }
}

void start_file_action(UiPresetAction action, const char *name, const char *new_name = "", bool overwrite = false)
{
    if (s_file_busy) return;
    s_file_request = {};
    s_file_request.action = action;
    s_file_request.overwrite = overwrite;
    snprintf(s_file_request.name, sizeof(s_file_request.name), "%s", name);
    snprintf(s_file_request.new_name, sizeof(s_file_request.new_name), "%s", new_name);
    s_file_busy = request_data(DataKind::File);
}

lv_obj_t *preset_popup(const char *title, bool close_button = false)
{
    lv_obj_t *box = create_popup(title, close_button);
    s_preset_box = box;
    lv_obj_add_event_cb(box, [](lv_event_t *e) {
        if (s_preset_box == lv_event_get_target(e)) s_preset_box = nullptr;
    }, LV_EVENT_DELETE, nullptr);
    return box;
}

lv_obj_t *preset_popup_text(lv_obj_t *box, const char *text)
{
    lv_obj_t *label = ui_label(lv_msgbox_get_content(box), text, &lv_font_montserrat_18);
    lv_obj_set_width(label, LV_PCT(100));
    return label;
}

// Cancel and the button that does it; both close the popup.
lv_obj_t *preset_popup_buttons(lv_obj_t *box, const char *caption, lv_event_cb_t action)
{
    lv_obj_t *row = ui_flex(lv_msgbox_get_content(box), LV_FLEX_FLOW_ROW, 12);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    const auto button = [row](const char *name) {
        lv_obj_t *obj = ui_button(row, name, &lv_font_montserrat_18);
        lv_obj_set_size(obj, 150, 56);
        lv_obj_add_event_cb(obj, [](lv_event_t *) {
            if (s_preset_box != nullptr) ui_popup_close_async(s_preset_box);
        }, LV_EVENT_CLICKED, nullptr);
        return obj;
    };
    button("Cancel");
    lv_obj_t *confirm = button(caption);
    lv_obj_add_event_cb(confirm, action, LV_EVENT_CLICKED, nullptr);
    return confirm;
}

// Cancel, or the red button that cannot be undone.
void ask_preset(const char *text, const char *caption, lv_event_cb_t action)
{
    lv_obj_t *box = preset_popup("Presets");
    lv_obj_set_style_margin_bottom(preset_popup_text(box, text), 16, 0);
    lv_obj_set_style_bg_color(preset_popup_buttons(box, caption, action), UI_C_PANIC, 0);
    ui_popup_show(box);
}

// ---- Program number: which Program Change message selects the preset s_naming_preset ----

lv_obj_t *s_program_roller = nullptr, *s_program_owner = nullptr;
int s_program_wanted = 0; // 0 = none

void show_program_owner()
{
    char owner[64] = {};
    const int number = static_cast<int>(lv_roller_get_selected(s_program_roller));
    const bool taken = number > 0 && ui_program_owner(number, owner, sizeof(owner)) && strcmp(owner, s_naming_preset) != 0;
    if (taken) lv_label_set_text_fmt(s_program_owner, "%d belongs to \"%s\"", number, owner);
    else lv_label_set_text(s_program_owner, number == 0 ? "No Program Change selects this preset" : "");
}

void action_assign_program(lv_event_t *)
{
    s_program_wanted = static_cast<int>(lv_roller_get_selected(s_program_roller)); // the popup closes after this event
    char owner[64] = {};
    if (s_program_wanted == 0 || !ui_program_owner(s_program_wanted, owner, sizeof(owner)) || strcmp(owner, s_naming_preset) == 0) {
        ui_preset_program_set(s_naming_preset, s_program_wanted);
        return;
    }
    char text[224];
    snprintf(text, sizeof(text), "Program number %d belongs to \"%s\". Give it to \"%s\"?", s_program_wanted, owner, s_naming_preset);
    ask_preset(text, "Give", [](lv_event_t *) { ui_preset_program_set(s_naming_preset, s_program_wanted); });
}

void open_program_number()
{
    static char options[8 + 128 * 4] = {};
    if (options[0] == '\0') {
        size_t length = snprintf(options, sizeof(options), "None");
        for (int number = 1; number <= 128; ++number) length += snprintf(options + length, sizeof(options) - length, "\n%d", number);
    }
    lv_obj_t *box = preset_popup("Program number");
    preset_popup_text(box, s_naming_preset);
    lv_obj_t *row = ui_flex(lv_msgbox_get_content(box), LV_FLEX_FLOW_ROW, 16);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    s_program_roller = lv_roller_create(row);
    lv_obj_set_style_text_font(s_program_roller, &lv_font_montserrat_24, 0);
    lv_obj_set_width(s_program_roller, 130);
    lv_roller_set_options(s_program_roller, options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(s_program_roller, 3);
    lv_roller_set_selected(s_program_roller, static_cast<uint32_t>(ui_preset_program(s_naming_preset)), LV_ANIM_OFF);
    lv_obj_add_event_cb(s_program_roller, [](lv_event_t *) { show_program_owner(); }, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_t *texts = ui_flex(row, LV_FLEX_FLOW_COLUMN, 10, LV_FLEX_ALIGN_START);
    lv_obj_set_height(texts, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(texts, 1);
    s_program_owner = ui_label(texts, "", &lv_font_montserrat_16);
    lv_obj_set_width(s_program_owner, LV_PCT(100));
    lv_obj_t *hint = ui_label(texts, "Some programs count from 0: there, 0 selects number 1. "
                                     "Switched on in Settings > MIDI & Clock.", &lv_font_montserrat_14);
    lv_obj_set_width(hint, LV_PCT(100));
    lv_obj_set_style_text_color(hint, UI_C_DIM, 0);
    show_program_owner();
    lv_obj_set_style_margin_bottom(row, 12, 0);
    preset_popup_buttons(box, "Assign", action_assign_program);
    ui_popup_show(box);
}

void open_name_page(bool rename, const char *preset)
{
    s_naming_rename = rename;
    s_naming_pad = -1;
    lv_label_set_text(ui.name_heading, "Preset name");
    snprintf(s_naming_preset, sizeof(s_naming_preset), "%s", preset);
    char name[64];
    if (rename) snprintf(name, sizeof(name), "%s", preset);
    else ui_preset_free_name(preset, name, sizeof(name));
    if (rename) lv_label_set_text_fmt(ui.name_title, "Rename \"%s\" to:", preset);
    else lv_label_set_text(ui.name_title, "Save the sound as it is now, with all changed controls, as:");
    lv_label_set_text(ui.name_message, "");
    // An older name may be longer than what can be typed here.
    const auto characters = std::count_if(name, name + strlen(name), [](char c) { return (c & 0xC0) != 0x80; }); // UTF-8
    lv_textarea_set_max_length(ui.name_field, std::max<uint32_t>(40, characters));
    lv_textarea_set_text(ui.name_field, name);
    lv_keyboard_set_mode(ui.name_keys, LV_KEYBOARD_MODE_TEXT_LOWER);
    hide_search_keys();
    ui_screen_load(ui.name_page);
}

void open_pad_name(int pad, const char *name)
{
    s_naming_pad = pad;
    lv_label_set_text(ui.name_heading, "Pad name");
    lv_label_set_text_fmt(ui.name_title, "Name of pad %d (empty = its note):", pad + 1);
    lv_label_set_text(ui.name_message, "");
    lv_textarea_set_max_length(ui.name_field, sizeof(PadName) - 1);
    lv_textarea_set_text(ui.name_field, name);
    lv_keyboard_set_mode(ui.name_keys, LV_KEYBOARD_MODE_TEXT_LOWER);
    ui_screen_load(ui.name_page);
}

void action_apply_name(lv_event_t *)
{
    if (s_naming_pad >= 0) {
        s_play_page.setPadName(s_naming_pad, lv_textarea_get_text(ui.name_field));
        ui_screen_load(ui.main);
        return;
    }
    if (s_file_busy) return;
    char name[sizeof(s_file_request.new_name)];
    const char *text = lv_textarea_get_text(ui.name_field);
    while (*text == ' ') ++text;
    size_t length = strlen(text);
    while (length > 0 && text[length - 1] == ' ') --length;
    if (length == 0 || length >= sizeof(name)) {
        lv_label_set_text(ui.name_message, length == 0 ? "Please enter a name." : "This name is too long.");
        return;
    }
    memcpy(name, text, length);
    name[length] = '\0';
    if (s_naming_rename && strcmp(name, s_naming_preset) == 0) {
        ui_screen_load(ui.main);
        return;
    }
    lv_label_set_text(ui.name_message, "Saving...");
    start_file_action(s_naming_rename ? UI_PRESET_RENAME : UI_PRESET_SAVE_AS, s_naming_preset, name);
}

void action_save_as(lv_event_t *)
{
    if (!s_presets_ready || s_file_busy) return;
    open_name_page(false, s_loaded_preset > 0 ? preset_list().entries[s_loaded_preset].file_name : "");
}

constexpr intptr_t kMenuLoad = -1, kMenuProgram = -2; // the others are UiPresetAction

void action_preset_menu(lv_event_t *e)
{
    const auto choice = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
    if (s_preset_box != nullptr) ui_popup_close_async(s_preset_box);
    if (choice == kMenuLoad) {
        if (ui_synth_load_preset(s_naming_preset)) action_back_to_main(nullptr);
    } else if (choice == UI_PRESET_RENAME) {
        char name[sizeof(s_naming_preset)];
        memcpy(name, s_naming_preset, sizeof(name));
        open_name_page(true, name);
    } else if (choice == UI_PRESET_DUPLICATE) {
        start_file_action(UI_PRESET_DUPLICATE, s_naming_preset);
    } else if (choice == kMenuProgram) {
        open_program_number();
    } else if (choice == UI_PRESET_DELETE) {
        char text[128];
        snprintf(text, sizeof(text), "Delete \"%s\"? This cannot be undone.", s_naming_preset);
        ask_preset(text, "Delete", [](lv_event_t *) { start_file_action(UI_PRESET_DELETE, s_naming_preset); });
    }
}

void open_preset_menu(const UiPresetEntry &preset)
{
    if (s_preset_box != nullptr || s_file_busy) return;
    // By name: the list may be read again while the menu is open.
    snprintf(s_naming_preset, sizeof(s_naming_preset), "%s", preset.file_name);
    lv_obj_t *box = preset_popup(preset_label(preset));
    lv_obj_t *list = lv_list_create(lv_msgbox_get_content(box));
    lv_obj_set_size(list, LV_PCT(100), LV_SIZE_CONTENT);
    const auto item = [list](const char *icon, const char *text, intptr_t choice) {
        lv_obj_t *button = lv_list_add_button(list, icon, text);
        lv_obj_set_height(button, 60);
        lv_obj_set_flex_align(button, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_text_font(button, &lv_font_montserrat_18, 0);
        lv_obj_add_event_cb(button, action_preset_menu, LV_EVENT_CLICKED, reinterpret_cast<void *>(choice));
    };
    const bool named = preset.file_name[0] != '\0';
    item(LV_SYMBOL_PLAY, "Load", kMenuLoad);
    if (named) item(LV_SYMBOL_EDIT, "Rename", UI_PRESET_RENAME);
    item(LV_SYMBOL_COPY, "Duplicate", UI_PRESET_DUPLICATE);
    if (named) item(LV_SYMBOL_LIST, "Program number", kMenuProgram);
    if (named) item(LV_SYMBOL_TRASH, "Delete", UI_PRESET_DELETE);
    ui_popup_show(box);
}

// The storage worker has finished s_file_request. The list follows with ui_preset_names_sequence().
void finish_file_action()
{
    s_file_busy = false;
    const UiPresetRequest &done = s_file_request;
    const bool naming = lv_screen_active() == ui.name_page;
    if (done.result == UI_PRESET_OK) {
        if (done.action == UI_PRESET_RENAME || done.action == UI_PRESET_DUPLICATE)
            memcpy(s_reveal_preset, done.new_name, sizeof(s_reveal_preset));
        if (naming) ui_screen_load(ui.main);
        if (done.action == UI_PRESET_SAVE_AS) action_back_to_main(nullptr);
        return;
    }
    if (done.action == UI_PRESET_SAVE_AS && done.result == UI_PRESET_NAME_TAKEN && naming) {
        lv_label_set_text(ui.name_message, "");
        char text[160];
        snprintf(text, sizeof(text), "There already is a preset \"%s\". Overwrite it?", done.new_name);
        ask_preset(text, "Overwrite", [](lv_event_t *) {
            char name[sizeof(s_file_request.new_name)];
            memcpy(name, s_file_request.new_name, sizeof(name));
            start_file_action(UI_PRESET_SAVE_AS, s_naming_preset, name, true);
        });
        return;
    }
    if (naming) {
        lv_label_set_text(ui.name_message, preset_error(done.result));
        return;
    }
    if (s_preset_box != nullptr) ui_popup_close(s_preset_box);
    lv_obj_t *box = preset_popup("Presets", true);
    preset_popup_text(box, preset_error(done.result));
    ui_popup_show(box);
}

void apply_data_results()
{
    if (s_data_results == nullptr) return;
    DataResult result{};
    while (xQueueReceive(s_data_results, &result, 0) == pdTRUE) {
        const auto &request = result.request;
        const unsigned index = static_cast<unsigned>(request.kind);
        if (request.kind == DataKind::File) { // counts whatever preset is loaded by now
            finish_file_action();
            continue;
        }
        if ((request.kind != DataKind::Page && request.generation != s_data_generation[index].load()) ||
            request.presetSequence != s_knob_preset_sequence ||
            (request.kind == DataKind::Page && request.layoutSequence != s_shown_layout_sequence)) {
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
                    const UiStripRedraw strips(ui.window);
                    s_page_view.show(lv_win_get_content(ui.window), *controls, s_page_id);
                    s_page_view.setHidden(s_presets_open || s_play_open);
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
            if (s_tab_list != nullptr) {
                populate_pages();
                // A preset starts on its first page. s_page_id is empty after a preset change, and
                // unknown when the page was deleted.
                if (s_tab_list->count > 0 && cached_page_index(s_page_id) < 0)
                    snprintf(s_page_id, sizeof(s_page_id), "%s", s_tab_list->ids[0]);
            }
            else if (s_pages_box != nullptr) {
                lv_obj_t *content = lv_msgbox_get_content(s_pages_box);
                lv_obj_clean(content);
                lv_label_set_text(lv_label_create(content), "Could not load the pages");
            }
            show_page();
            break;
        case DataKind::Presets:
            if (result.data != nullptr) {
                const bool changed = !s_presets_ready || memcmp(&preset_list(), result.data, sizeof(preset_list())) != 0;
                preset_list() = *static_cast<UiPresetList *>(result.data);
                s_presets_ready = true;
                if (changed) populate_presets();
                reveal_preset();
            } else if (!s_presets_ready) {
                preset_list().count = 0;
                lv_table_set_cell_value(ui.presets, 0, 0, "Could not load the presets");
            }
            break;
        default: break;
        }
        heap_caps_free(result.data);
    }
}

lv_point_t s_preset_press = {}; // where the finger went down on the preset table

// A list that fits on the screen does not scroll, so a swipe over it would count as a tap.
bool preset_swiped()
{
    lv_indev_t *finger = lv_indev_active();
    if (finger == nullptr) return false;
    lv_point_t point;
    lv_indev_get_point(finger, &point);
    return std::abs(point.x - s_preset_press.x) > 20 || std::abs(point.y - s_preset_press.y) > 20;
}

void action_select_preset(lv_event_t *)
{
    if (preset_swiped()) {
        hide_search_keys();
        return;
    }
    uint32_t row = LV_TABLE_CELL_NONE;
    uint32_t column = LV_TABLE_CELL_NONE;
    lv_table_get_selected_cell(ui.presets, &row, &column);
    if (row == LV_TABLE_CELL_NONE || row == 0 || row > s_preset_row_count) return;
    const UiPresetEntry &preset = preset_list().entries[s_preset_rows[row - 1]];
    if (column == kPresetMenuColumn) open_preset_menu(preset);
    else if (ui_synth_load_preset(preset.file_name)) action_back_to_main(nullptr);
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
        if ((activity.isEnvelope ? !s_page_view.showsEnvelope(activity.sourceId) : !s_page_view.apply(activity, true)) &&
            activityNowUs - activity.updatedUs < activity.durationUs())
            s_knob_overlay.update(activity, true);
    }
    s_page_view.tick();
    s_knob_overlay.tick(esp_timer_get_time());
}

void update_runtime_labels()
{
    UiSynthStatus synth{};
    ui_synth_status(&synth);
    const uint32_t layout_sequence = ui_layout_sequence();
    if (s_knob_preset_sequence != synth.preset_change_sequence)
    {
        // Another preset starts on its first page (see apply_data_results()); saving the same
        // one again keeps the page.
        static char shown_preset[sizeof(synth.preset_name)] = {};
        if (strcmp(shown_preset, synth.preset_name) != 0) {
            snprintf(shown_preset, sizeof(shown_preset), "%s", synth.preset_name);
            s_page_id[0] = '\0';
        }
        s_shown_layout_sequence = layout_sequence;
        release_notes();
        s_knob_overlay.clear();
        clear_page_cache();
        s_knob_preset_sequence = synth.preset_change_sequence;
        if (s_pages_box != nullptr) ui_popup_close(s_pages_box);
        request_data(DataKind::Tabs); // the page follows once its tab is known
        request_data(DataKind::Presets);
    }
    else if (s_shown_layout_sequence != layout_sequence)
    {
        // Same preset, only drawn differently: the preset list stays (reading the presets from
        // flash again would disturb the running audio). The tabs may have been renamed.
        s_shown_layout_sequence = layout_sequence;
        clear_page_cache();
        if (s_pages_box != nullptr) ui_popup_close(s_pages_box);
        request_data(DataKind::Tabs);
    }
    static uint32_t names_sequence = 0;
    if (const uint32_t sequence = ui_preset_names_sequence(); sequence != names_sequence) {
        names_sequence = sequence;
        request_data(DataKind::Presets);
    }
    static uint32_t programs_sequence = 0;
    if (const uint32_t sequence = ui_preset_programs_sequence(); sequence != programs_sequence) {
        programs_sequence = sequence;
        if (s_presets_ready) populate_presets();
    }
    apply_data_results();
    if (const int loaded = static_cast<int>(synth.preset_number) - 1; loaded != s_loaded_preset) {
        s_loaded_preset = loaded;
        if (!lv_obj_has_flag(ui.presets, LV_OBJ_FLAG_HIDDEN)) lv_obj_invalidate(ui.presets);
        reveal_preset();
    }
    prefetch_pages();
    dispatch_data_requests();
    update_control_activity(synth.preset_change_sequence);
    set_label_text(ui.midi, synth.midi_name[0] != '\0' ? synth.midi_name : "No MIDI");

    set_label_fmt(ui.preset, "%u - %s", static_cast<unsigned>(synth.preset_number),
                  synth.preset_name[0] != '\0' ? synth.preset_name : ui_safe_start() ? "Safe start" : "Current");
    // Kept while the tabs are loading, so that a saved layout does not redraw it.
    if (const int page = cached_page_index(s_page_id); page >= 0) set_label_text(ui.page, s_tab_list->titles[page]);
    set_label_fmt(ui.voices, "Voices: %u / %u", synth.active_voices, synth.maximum_voices);
    set_label_fmt(ui.underruns, "Underruns: %lu", static_cast<unsigned long>(synth.underruns));
    // The arrow: where a learned controller has to go before it takes over.
    const auto arrow = [](int direction) { return direction > 0 ? " " LV_SYMBOL_UP : direction < 0 ? " " LV_SYMBOL_DOWN : ""; };
    if (synth.clock_missing) set_label_text(ui.bpm, "no clock");
    else set_label_fmt(ui.bpm, "%.2f BPM%s", static_cast<double>(synth.master_clock_bpm), arrow(synth.tempo_direction));
    set_label_fmt(ui.volume_label, "Vol%s", synth.volume_direction != 0 ? arrow(synth.volume_direction) : ":");
    if (lv_obj_has_state(ui.transport, LV_STATE_CHECKED) != synth.transport_running) {
        lv_obj_set_state(ui.transport, LV_STATE_CHECKED, synth.transport_running);
        lv_label_set_text(lv_obj_get_child(ui.transport, 0), synth.transport_running ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY);
    }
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
    set_label_text(ui.wifi_status, text);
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
    if (s_scan_box != nullptr) ui_popup_close_async(s_scan_box);
}

void show_scan_results()
{
    if (s_scan_box != nullptr || s_scan == nullptr) return;
    lv_obj_t *box = create_popup("WiFi networks");
    s_scan_box = box;
    lv_obj_add_event_cb(box, [](lv_event_t *) { s_scan_box = nullptr; }, LV_EVENT_DELETE, nullptr);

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
    ui_popup_show(box);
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

void action_open_settings(lv_event_t *) { ui_screen_load(ui.settings); }

void set_hidden(lv_obj_t *obj, bool hidden)
{
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) != hidden) lv_obj_set_flag(obj, LV_OBJ_FLAG_HIDDEN, hidden);
}

// The setting can change in the web UI too.
void panic_tick()
{
    const bool visible = ui_panic_visible();
    set_hidden(ui.panic, !visible);
    if (lv_obj_has_state(ui.show_panic, LV_STATE_CHECKED) != visible)
        lv_obj_set_state(ui.show_panic, LV_STATE_CHECKED, visible);
}
void action_close_settings(lv_event_t *) { ui_screen_load(ui.main); }

void action_open_wifi(lv_event_t *)
{
    char ssid[33] = {};
    ui_wifi_configured_ssid(ssid, sizeof(ssid));
    lv_textarea_set_text(ui.ssid, ssid);
    lv_textarea_set_text(ui.password, "");
    lv_keyboard_set_textarea(ui.keyboard, ui.ssid);
    s_settings_status_hold_us = 0;
    ui_screen_load(ui.wifi);
}

// Save button on the main screen: one explicit save of the Knob/Button changes; the button
// confirms for a moment what happened.
void action_save_parameters(lv_event_t *)
{
    lv_obj_t *label = lv_obj_get_child(ui.save, 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, ui_save_parameters() ? "Saved" : "No\nchanges");
    if (s_save_label_timer != nullptr) lv_timer_delete(s_save_label_timer);
    s_save_label_timer = lv_timer_create([](lv_timer_t *) {
        lv_obj_t *icon = lv_obj_get_child(ui.save, 0);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_30, 0);
        lv_label_set_text(icon, LV_SYMBOL_SAVE);
        s_save_label_timer = nullptr; // one-shot: LVGL deletes it after this call
    }, 1500, nullptr);
    lv_timer_set_repeat_count(s_save_label_timer, 1);
}

// ---- Bluetooth popup ----

lv_obj_t *s_ble_box = nullptr, *s_ble_status = nullptr, *s_ble_scan = nullptr, *s_ble_list = nullptr;
UiBleState *s_ble = nullptr;    // [0] as shown, [1] scratch; PSRAM, allocated on first use
char s_ble_target[sizeof(UiBleDevice::mac)] = {}; // being connected
bool s_ble_failed = false;
char s_ble_forget[18] = {}; // asked once for this device: the second tap forgets it
int64_t s_ble_forget_until_us = 0;
bool s_ble_rebuild = false;
int64_t s_ble_poll_us = 0;

void ble_action(UiBleAction action, const char *mac = "")
{
    const bool ok = ui_ble_action(action, mac);
    snprintf(s_ble_target, sizeof(s_ble_target), "%s", ok && action == UI_BLE_CONNECT ? mac : "");
    s_ble_failed = !ok;
    s_ble_poll_us = 0;
}

void populate_ble()
{
    const int32_t scroll = lv_obj_get_scroll_y(s_ble_list);
    lv_obj_clean(s_ble_list);
    for (uint8_t i = 0; i < s_ble->count; ++i) {
        const UiBleDevice &device = s_ble->devices[i];
        lv_obj_t *row = ui_flex(s_ble_list, LV_FLEX_FLOW_ROW, 8);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_t *texts = ui_flex(row, LV_FLEX_FLOW_COLUMN, 2, LV_FLEX_ALIGN_START);
        lv_obj_set_height(texts, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(texts, 1);
        lv_obj_t *name = ui_line(texts, &lv_font_montserrat_18, LV_PCT(100));
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_label_set_text(name, device.name[0] != '\0' ? device.name : "Unnamed device");
        lv_obj_t *details = ui_line(texts, &lv_font_montserrat_14, LV_PCT(100));
        lv_label_set_text_fmt(details, "%s%s%s%s", device.connected ? "Connected  " : "", device.device_class,
                              device.device_class[0] != '\0' ? "  " : "", device.mac);
        lv_obj_set_style_text_color(details, device.connected ? lv_color_hex(0x4ade80) : UI_C_DIM, 0);

        const auto button = [&](const char *text, int32_t width, lv_event_cb_t action) {
            lv_obj_t *obj = ui_button(row, text, &lv_font_montserrat_16);
            lv_obj_set_size(obj, width, 48);
            lv_obj_set_style_pad_hor(obj, 0, 0);
            lv_obj_add_event_cb(obj, action, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            return obj;
        };
        // The next settings_tick() rebuilds the rows, so the handlers never delete their own button.
        if (device.known) {
            lv_obj_t *automatic = button("Auto", 64, [](lv_event_t *e) {
                const UiBleDevice &d = s_ble->devices[reinterpret_cast<uintptr_t>(lv_event_get_user_data(e))];
                ble_action(d.autoconnect ? UI_BLE_AUTO_OFF : UI_BLE_AUTO_ON, d.mac);
            });
            lv_obj_set_state(automatic, LV_STATE_CHECKED, device.autoconnect);
            const bool asked = strcmp(device.mac, s_ble_forget) == 0;
            lv_obj_t *forget = button(asked ? "Sure?" : "Forget", 80, [](lv_event_t *e) {
                const UiBleDevice &d = s_ble->devices[reinterpret_cast<uintptr_t>(lv_event_get_user_data(e))];
                if (strcmp(d.mac, s_ble_forget) == 0) {
                    s_ble_forget[0] = '\0';
                    ble_action(UI_BLE_FORGET, d.mac);
                } else {
                    snprintf(s_ble_forget, sizeof(s_ble_forget), "%s", d.mac);
                    s_ble_forget_until_us = esp_timer_get_time() + 3000000;
                }
                s_ble_rebuild = true;
            });
            if (asked) lv_obj_set_style_bg_color(forget, UI_C_PANIC, 0);
        }
        button(device.connected ? "Disconnect" : "Connect", 116, [](lv_event_t *e) {
            const UiBleDevice &d = s_ble->devices[reinterpret_cast<uintptr_t>(lv_event_get_user_data(e))];
            ble_action(d.connected ? UI_BLE_DISCONNECT : UI_BLE_CONNECT, d.mac);
        });
    }
    lv_obj_update_layout(s_ble_list);
    lv_obj_scroll_to_y(s_ble_list, scroll, LV_ANIM_OFF);
}

void ble_tick()
{
    if (s_ble_box == nullptr) return;
    const int64_t now_us = esp_timer_get_time();
    if (s_ble_forget[0] != '\0' && now_us > s_ble_forget_until_us) {
        s_ble_forget[0] = '\0';
        s_ble_rebuild = true;
    }
    if (!s_ble_rebuild && now_us - s_ble_poll_us < 300000) return;
    const bool first = lv_obj_get_child_count(s_ble_list) == 0;
    s_ble_poll_us = now_us;
    UiBleState &next = s_ble[1];
    ui_ble_state(&next);
    if (first || s_ble_rebuild || next.count != s_ble->count || memcmp(next.devices, s_ble->devices, sizeof(next.devices)) != 0) {
        s_ble_rebuild = false;
        *s_ble = next;
        populate_ble();
    }
    int connected = 0;
    const UiBleDevice *target = nullptr;
    for (uint8_t i = 0; i < next.count; ++i) {
        connected += next.devices[i].connected;
        if (strcmp(next.devices[i].mac, s_ble_target) == 0) target = &next.devices[i];
    }
    if (s_ble_target[0] != '\0' && !next.connecting) { // the attempt has ended
        s_ble_failed = target == nullptr || !target->connected;
        s_ble_target[0] = '\0';
    }
    lv_obj_set_state(s_ble_scan, LV_STATE_DISABLED, !next.ready || next.scanning || s_ble_target[0] != '\0');
    if (!next.ready) set_label_text(s_ble_status, "Bluetooth not ready");
    else if (s_ble_target[0] != '\0') set_label_text(s_ble_status, "Connecting...");
    else if (next.scanning) set_label_text(s_ble_status, "Scanning...");
    else if (s_ble_failed) set_label_text(s_ble_status, "That did not work. Is the device on?");
    else set_label_fmt(s_ble_status, "%d connected", connected);
}

void action_open_ble(lv_event_t *)
{
    if (s_ble_box != nullptr) return;
    if (s_ble == nullptr)
        s_ble = static_cast<UiBleState *>(heap_caps_calloc(2, sizeof(UiBleState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_ble == nullptr) return;
    s_ble_box = create_popup("Bluetooth", true);
    s_ble_forget[0] = '\0';
    lv_obj_add_event_cb(s_ble_box, [](lv_event_t *) { s_ble_box = nullptr; }, LV_EVENT_DELETE, nullptr);
    lv_obj_t *content = lv_msgbox_get_content(s_ble_box);
    lv_obj_t *head = ui_flex(content, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(head, LV_PCT(100), LV_SIZE_CONTENT);
    s_ble_status = ui_line(head, &lv_font_montserrat_18, 0);
    lv_obj_set_flex_grow(s_ble_status, 1);
    s_ble_scan = ui_button(head, "Scan", &lv_font_montserrat_16);
    lv_obj_set_size(s_ble_scan, 116, 48);
    lv_obj_add_event_cb(s_ble_scan, [](lv_event_t *) { ble_action(UI_BLE_SCAN); }, LV_EVENT_CLICKED, nullptr);
    s_ble_list = ui_flex(content, LV_FLEX_FLOW_COLUMN, 10, LV_FLEX_ALIGN_START);
    lv_obj_set_size(s_ble_list, LV_PCT(100), std::min<int32_t>(300, popup_list_height() - 90));
    lv_obj_add_flag(s_ble_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_ble_list, LV_DIR_VER);
    lv_obj_add_style(s_ble_list, &uitheme::styles().scroll, LV_PART_SCROLLBAR);
    ui_popup_show(s_ble_box);
    ble_action(UI_BLE_SCAN);
}

// ---- Global MIDI Controls page ----

struct MidiRow {
    lv_obj_t *binding, *learn, *clear;
} s_midi_rows[UI_MIDI_TARGETS] = {};
lv_obj_t *s_midi_volume = nullptr, *s_midi_volume_value = nullptr;

// Also follows changes made in the browser and a learned volume controller being moved.
void midi_tick()
{
    UiGlobalMidi state;
    if (ui.midi_page == nullptr || lv_screen_active() != ui.midi_page || !ui_global_midi_state(&state)) return;
    for (int i = 0; i < UI_MIDI_TARGETS; ++i) {
        const MidiRow &row = s_midi_rows[i];
        const bool cc = state.cc[i] >= 0, learned = cc || state.panel[i] != 0, learning = state.learning == i;
        if (learning) set_label_text(row.binding, "Move the controller now");
        else if (cc && state.panel[i] != 0)
            set_label_fmt(row.binding, "CC %d (Ch %d), Panel %u", state.cc[i], state.channel[i] + 1, state.panel[i]);
        else if (cc) set_label_fmt(row.binding, "CC %d (Ch %d)", state.cc[i], state.channel[i] + 1);
        else if (learned) set_label_fmt(row.binding, "Panel %u", state.panel[i]);
        else set_label_text(row.binding, "Not learned");
        if (lv_obj_has_state(row.learn, LV_STATE_CHECKED) != learning) {
            lv_obj_set_state(row.learn, LV_STATE_CHECKED, learning);
            lv_label_set_text(lv_obj_get_child(row.learn, 0), learning ? "Cancel" : "Learn");
        }
        if (lv_obj_has_state(row.clear, LV_STATE_DISABLED) == learned)
            lv_obj_set_state(row.clear, LV_STATE_DISABLED, !learned);
    }
    const auto percent = static_cast<int32_t>(state.volume * 100.0f + 0.5f);
    if (!lv_obj_has_state(s_midi_volume, LV_STATE_PRESSED) && lv_slider_get_value(s_midi_volume) != percent)
        lv_slider_set_value(s_midi_volume, percent, LV_ANIM_OFF);
    set_label_fmt(s_midi_volume_value, "%d%%", static_cast<int>(percent));
}

// ---- Panel page: encoders, buttons and pots wired to the board ----

struct PanelRow {
    lv_obj_t *row, *name, *use, *assign, *clear;
} s_panel_rows[panel::kElements] = {};
UiPanelElement s_panel_elements[panel::kElements];
int s_assigning = 0; // element waiting for a tap on a control, 0 = none
lv_obj_t *s_assign_cover = nullptr, *s_assign_hint = nullptr;

void panel_tick()
{
    const bool any = ui_panel_elements(s_panel_elements);
    if (lv_obj_has_flag(ui.panel_topic, LV_OBJ_FLAG_HIDDEN) == any) lv_obj_set_flag(ui.panel_topic, LV_OBJ_FLAG_HIDDEN, !any);
    if (ui.panel_page == nullptr || lv_screen_active() != ui.panel_page) return;
    for (int i = 0; i < panel::kElements; ++i) {
        const PanelRow &row = s_panel_rows[i];
        const UiPanelElement &e = s_panel_elements[i];
        if (lv_obj_has_flag(row.row, LV_OBJ_FLAG_HIDDEN) == e.exists) lv_obj_set_flag(row.row, LV_OBJ_FLAG_HIDDEN, !e.exists);
        if (!e.exists) continue;
        set_label_fmt(row.name, "P%d  %s", i + 1, e.name[0] ? e.name : e.pot ? "Pot" : e.turns ? "Encoder" : "Button");
        const char *open_page = e.automatic ? "Open page" : "No function";
        const char *turn = e.turn_learned ? "Learned" : e.turn_function != nullptr ? e.turn_function : open_page;
        const char *press = e.press_learned             ? "Learned"
                            : e.press_function != nullptr ? e.press_function
                            : e.turns                     ? "Reset"
                                                          : open_page;
        if (e.turns && e.presses) set_label_fmt(row.use, "%s | Push: %s", turn, press);
        else set_label_text(row.use, e.turns ? turn : press);
        const bool learned = e.turn_learned || e.press_learned;
        if (lv_obj_has_state(row.clear, LV_STATE_DISABLED) == learned) lv_obj_set_state(row.clear, LV_STATE_DISABLED, !learned);
    }
}

void stop_assigning()
{
    if (s_assign_cover != nullptr) lv_obj_delete_async(s_assign_cover);
    if (s_assign_hint != nullptr) lv_obj_delete_async(s_assign_hint);
    s_assign_cover = s_assign_hint = nullptr;
    s_assigning = 0;
}

// The next tap on a control of the open page gives it to the element. The sidebar stays usable, to change the page.
void start_assigning(int element)
{
    if (s_assigning != 0) stop_assigning();
    s_assigning = element;
    action_back_to_main(nullptr);
    if (s_play_open) action_toggle_play(nullptr);
    ui_screen_load(ui.main);
    lv_area_t area;
    lv_obj_update_layout(ui.main);
    lv_obj_get_coords(lv_win_get_content(ui.window), &area);
    s_assign_cover = lv_obj_create(ui.main);
    lv_obj_remove_style_all(s_assign_cover);
    lv_obj_set_pos(s_assign_cover, area.x1, area.y1);
    lv_obj_set_size(s_assign_cover, lv_area_get_width(&area), lv_area_get_height(&area));
    lv_obj_add_flag(s_assign_cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_assign_cover, [](lv_event_t *) {
        lv_point_t point;
        lv_indev_get_point(lv_indev_active(), &point);
        const UiPanelElement &e = s_panel_elements[s_assigning - 1];
        const char *problem = s_page_view.learnPanel(point, s_assigning, e.turns, e.presses, e.pot);
        if (problem == nullptr) stop_assigning();
        else lv_label_set_text(lv_obj_get_child(s_assign_hint, 0), problem);
    }, LV_EVENT_SHORT_CLICKED, nullptr);
    char text[64];
    snprintf(text, sizeof(text), "Tap the control for P%d. Tap here to cancel.", element);
    s_assign_hint = ui_button(ui.main, text, &lv_font_montserrat_16);
    lv_obj_set_size(s_assign_hint, LV_SIZE_CONTENT, 44);
    lv_obj_set_style_pad_hor(s_assign_hint, 16, 0);
    lv_obj_align(s_assign_hint, LV_ALIGN_BOTTOM_MID, 0, -kStatusHeight - 8);
    lv_obj_add_event_cb(s_assign_hint, [](lv_event_t *) { stop_assigning(); }, LV_EVENT_CLICKED, nullptr);
}

void action_open_panel(lv_event_t *)
{
    ui_screen_load(ui.panel_page);
    panel_tick();
}

// ---- MIDI & Clock page ----

lv_obj_t *s_midi_switches[UI_MIDI_SWITCHES] = {};
lv_obj_t *s_restart = nullptr, *s_program_channel = nullptr;

bool port_unchanged() { return ((ui_midi_switches() >> UI_MIDI_COMPUTER_PORT) & 1) == ui_midi_computer_port_active(); }

// Also follows changes made in the browser.
void clock_tick()
{
    if (ui.clock_page == nullptr || lv_screen_active() != ui.clock_page) return;
    const uint8_t switches = ui_midi_switches();
    for (int i = 0; i < UI_MIDI_SWITCHES; ++i) {
        lv_obj_t *control = s_midi_switches[i];
        const bool on = ((switches >> i) & 1) != 0;
        if (control != nullptr && lv_obj_has_state(control, LV_STATE_CHECKED) != on) lv_obj_set_state(control, LV_STATE_CHECKED, on);
    }
    if (const int channel = ui_midi_program_channel(); channel == 0) set_label_text(s_program_channel, "All ch.");
    else set_label_fmt(s_program_channel, "Ch. %d", channel);
    const bool flashing = port_unchanged();
    const bool hidden = flashing && !ui_midi_computer_port_active();
    if (lv_obj_has_flag(s_restart, LV_OBJ_FLAG_HIDDEN) != hidden) lv_obj_set_flag(s_restart, LV_OBJ_FLAG_HIDDEN, hidden);
    set_label_text(lv_obj_get_child(s_restart, 0), lv_obj_has_state(s_restart, LV_STATE_CHECKED) ? "Tap again to restart"
                                                   : flashing                                  ? "Restart for flashing"
                                                                                               : "Restart now");
}

void action_open_clock(lv_event_t *)
{
    ui_screen_load(ui.clock_page);
    clock_tick();
}

void action_open_midi(lv_event_t *)
{
    ui_screen_load(ui.midi_page);
    midi_tick();
}

void action_midi_volume(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED && code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
    ui_master_volume_set(lv_slider_get_value(s_midi_volume) / 100.0f, code != LV_EVENT_VALUE_CHANGED);
}

// ---- After a crash ----

void action_open_crash(lv_event_t *)
{
    UiCrash crash;
    if (!ui_crash_report(&crash)) return; // deleted in the browser meanwhile
    lv_obj_t *box = create_popup("Last crash", true);
    const auto line = [box](const char *text, const lv_font_t *font) {
        lv_obj_t *label = ui_label(lv_msgbox_get_content(box), text, font);
        lv_obj_set_width(label, LV_PCT(100));
        return label;
    };
    line(crash.title, &lv_font_montserrat_18);
    if (crash.detail[0] != '\0') line(crash.detail, &lv_font_montserrat_16);
    line(crash.facts, &lv_font_montserrat_16);
    lv_obj_t *hint = line("The browser can download the core dump and delete this report.", &lv_font_montserrat_14);
    lv_obj_set_style_text_color(hint, UI_C_DIM, 0);
    ui_popup_show(box);
}

// A message above the status bar for a few seconds; a tap closes it and does `action`.
void show_hint(const char *text, lv_event_cb_t action)
{
    static lv_obj_t *hints = nullptr; // several stand above each other
    if (hints == nullptr) {
        hints = ui_flex(lv_layer_top(), LV_FLEX_FLOW_COLUMN, 8);
        lv_obj_align(hints, LV_ALIGN_BOTTOM_MID, 0, -kStatusHeight - 8);
    }
    lv_obj_t *hint = ui_button(hints, text, &lv_font_montserrat_16);
    lv_obj_set_size(hint, LV_SIZE_CONTENT, 44);
    lv_obj_set_style_pad_hor(hint, 16, 0);
    lv_obj_add_event_cb(hint, [](lv_event_t *e) { lv_obj_delete_async(lv_event_get_target_obj(e)); }, LV_EVENT_CLICKED, nullptr);
    if (action != nullptr) lv_obj_add_event_cb(hint, action, LV_EVENT_CLICKED, nullptr);
    lv_obj_delete_delayed(hint, 10000);
}

// Once after the start that followed a crash; a tap opens the details.
void show_crash_hint()
{
    UiCrash crash;
    if (!ui_crash_report(&crash) || !crash.fresh) return;
    char text[128];
    snprintf(text, sizeof(text), LV_SYMBOL_WARNING "  %s. Tap for details.", crash.title);
    show_hint(text, action_open_crash);
}

// ---- Setup hotspot ----

// Text for the "WIFI:" QR code phones read; some characters have to be escaped.
void append_wifi_qr(char *out, size_t size, const char *text)
{
    size_t length = strlen(out);
    for (; *text != '\0' && length + 2 < size; ++text) {
        if (strchr("\\;,:\"", *text) != nullptr) out[length++] = '\\';
        out[length++] = *text;
    }
    out[length] = '\0';
}

void action_open_hotspot(lv_event_t *)
{
    char ssid[33] = {}, password[65] = {};
    if (!ui_hotspot(ssid, sizeof(ssid), password, sizeof(password))) return; // closed meanwhile
    lv_obj_t *box = create_popup("Hotspot", true);
    lv_obj_t *row = ui_flex(lv_msgbox_get_content(box), LV_FLEX_FLOW_ROW, 20);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);

    char code[256];
    snprintf(code, sizeof(code), "WIFI:T:%s;S:", password[0] != '\0' ? "WPA" : "nopass");
    append_wifi_qr(code, sizeof(code), ssid);
    if (password[0] != '\0') {
        strlcat(code, ";P:", sizeof(code));
        append_wifi_qr(code, sizeof(code), password);
    }
    strlcat(code, ";;", sizeof(code));
    lv_obj_t *qr = lv_qrcode_create(row);
    lv_qrcode_set_size(qr, 200);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    lv_qrcode_set_quiet_zone(qr, true);
    lv_qrcode_set_data(qr, code);

    lv_obj_t *texts = ui_flex(row, LV_FLEX_FLOW_COLUMN, 2, LV_FLEX_ALIGN_START);
    lv_obj_set_height(texts, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(texts, 1);
    const auto field = [texts](const char *caption, const char *value, const lv_font_t *font) {
        lv_obj_set_style_text_color(ui_label(texts, caption, &lv_font_montserrat_16), UI_C_DIM, 0);
        lv_obj_t *label = ui_label(texts, value, font);
        lv_obj_set_width(label, LV_PCT(100)); // long names wrap
        lv_obj_set_style_margin_bottom(label, 10, 0);
    };
    field("Network", ssid, &lv_font_montserrat_18);
    field("Password", password[0] != '\0' ? password : "None", &lv_font_montserrat_24);
    field("Setup", "Scan the code or join by hand. The setup page then opens by itself.", &lv_font_montserrat_16);
    ui_popup_show(box);
}

// The hotspot opens by itself when no known network is in reach: say so once each time.
void hotspot_tick()
{
    static bool shown = false;
    const bool active = ui_hotspot(nullptr, 0, nullptr, 0);
    if (active && !shown) show_hint(LV_SYMBOL_WIFI "  Hotspot opened. Tap for its name and password.", action_open_hotspot);
    shown = active;
    set_hidden(ui.hotspot, !active);
}

// ---- Device password ----

// Whoever stands in front of the device may remove a forgotten password.
void action_open_access(lv_event_t *)
{
    lv_obj_t *box = create_popup("Device password", true);
    lv_obj_t *text = ui_label(lv_msgbox_get_content(box), "The browser asks for a password. Forgotten? Remove it here and set "
                              "a new one in the browser.", &lv_font_montserrat_18);
    lv_obj_set_width(text, LV_PCT(100));
    lv_obj_t *remove = ui_button(lv_msgbox_get_content(box), "Remove the password", &lv_font_montserrat_18);
    lv_obj_set_size(remove, 300, 48);
    lv_obj_add_event_cb(remove, [](lv_event_t *e) {
        lv_obj_t *button = lv_event_get_target_obj(e);
        if (!lv_obj_has_state(button, LV_STATE_CHECKED)) { // the second tap does it
            lv_obj_add_state(button, LV_STATE_CHECKED);
            lv_label_set_text(lv_obj_get_child(button, 0), "Tap again to remove");
            return;
        }
        ui_device_password_clear();
        ui_popup_close_async(static_cast<lv_obj_t *>(lv_event_get_user_data(e)));
    }, LV_EVENT_CLICKED, box);
    ui_popup_show(box);
}

// ---- Battery ----

void battery_tick()
{
    constexpr int kLow = 10; // percent
    static int64_t next_us = 0;
    static bool warned = false;
    if (const int64_t now_us = esp_timer_get_time(); now_us >= next_us) {
        next_us = now_us + 10000000;
        request_data(DataKind::Battery);
    }
    const int battery = s_battery;
    set_hidden(ui.battery, battery < 0);
    if (battery < 0) return;
    const bool charging = battery >= kBatteryCharging;
    const int percent = battery % kBatteryCharging;
    const char *symbol = charging ? LV_SYMBOL_CHARGE : percent > 80 ? LV_SYMBOL_BATTERY_FULL : percent > 55 ? LV_SYMBOL_BATTERY_3
                       : percent > 30 ? LV_SYMBOL_BATTERY_2 : percent > kLow ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    set_label_fmt(ui.battery, "%s %d%%", symbol, percent);
    const bool low = !charging && percent <= kLow;
    if (lv_obj_has_state(ui.battery, LV_STATE_CHECKED) != low) lv_obj_set_state(ui.battery, LV_STATE_CHECKED, low);
    if (low && !warned) show_hint(LV_SYMBOL_BATTERY_EMPTY "  Battery almost empty. Save your changes.", nullptr);
    warned = low || (warned && !charging && percent <= kLow + 5); // no second hint around the limit
}

// ---- Recording to the SD card ----

void action_record(lv_event_t *)
{
    if (!ui_record_toggle()) show_hint(LV_SYMBOL_WARNING "  Recording could not be started.", nullptr);
}

void record_tick()
{
    UiRecord record{};
    ui_record_state(&record);
    set_hidden(ui.record, !record.available);
    if (lv_obj_has_state(ui.record, LV_STATE_CHECKED) != record.recording)
        lv_obj_set_state(ui.record, LV_STATE_CHECKED, record.recording);
    lv_obj_t *label = lv_obj_get_child(ui.record, 0);
    if (record.recording) set_label_fmt(label, LV_SYMBOL_STOP "  Stop %02lu:%02lu", static_cast<unsigned long>(record.seconds / 60),
                                        static_cast<unsigned long>(record.seconds % 60));
    else set_label_text(label, LV_SYMBOL_SD_CARD "  Record");
}

// ---- Display ----

constexpr int kDimMinutes[] = {0, 1, 2, 5, 10, 30, 60}; // 0 = never

void show_dim_after(int minutes)
{
    if (minutes == 0) lv_label_set_text(ui.dim_after, "Never");
    else lv_label_set_text_fmt(ui.dim_after, "%d min", minutes);
}

void action_dim_step(lv_event_t *e)
{
    const int current = ui_dim_after(), count = static_cast<int>(std::size(kDimMinutes));
    int index = 0;
    while (index + 1 < count && kDimMinutes[index + 1] <= current) ++index;
    const int next = std::clamp(index + static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))), 0, count - 1);
    ui_dim_after_set(kDimMinutes[next]);
    show_dim_after(kDimMinutes[next]);
}

void action_brightness(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_VALUE_CHANGED && code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
    const int percent = static_cast<int>(lv_slider_get_value(ui.brightness));
    ui_brightness_set(percent, code != LV_EVENT_VALUE_CHANGED);
    set_label_fmt(ui.brightness_value, "%d%%", percent);
}

void action_open_display(lv_event_t *)
{
    if (ui.brightness != nullptr) {
        lv_slider_set_value(ui.brightness, ui_brightness(), LV_ANIM_OFF);
        set_label_fmt(ui.brightness_value, "%d%%", ui_brightness());
    }
    show_dim_after(ui_dim_after());
    ui_screen_load(ui.display_page);
}

// Only while the settings page is shown: follow the Autosave setting (it can change in the
// web UI too) and the open Bluetooth popup.
void settings_tick()
{
    if (lv_screen_active() != ui.settings) return;
    const bool autosave = ui_autosave_get();
    if (lv_obj_has_state(ui.autosave, LV_STATE_CHECKED) != autosave)
        lv_obj_set_state(ui.autosave, LV_STATE_CHECKED, autosave);
    set_hidden(ui.crash, !ui_crash_report(nullptr));
    set_hidden(ui.access, !ui_device_password_set());
    record_tick();
    ble_tick();
}

// Only while the WiFi page is shown: collect a finished scan, refresh the connection status line.
void wifi_tick()
{
    if (ui.wifi == nullptr || lv_screen_active() != ui.wifi) return;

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
    set_label_text(ui.wifi_status, status);
}

// A firmware update from the browser covers the screen until the device restarts. Created on the
// first use; if the update fails, the main screen comes back.
void update_tick()
{
    static lv_obj_t *screen = nullptr, *text = nullptr, *bar = nullptr;
    static int shown = -1;
    const int progress = ui_update_progress();
    if (progress == shown) return;
    if (progress < 0) {
        ui_screen_load(ui.main);
    } else {
        if (screen == nullptr) {
            screen = lv_obj_create(nullptr);
            lv_obj_set_style_bg_color(screen, lv_color_hex(0x181b1f), 0);
            lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(screen, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_row(screen, 24, 0);
            text = ui_label(screen, "", &lv_font_montserrat_24);
            bar = lv_bar_create(screen);
            lv_obj_set_size(bar, popup_width(), 16);
            ui_label(screen, "Do not switch the device off.", &lv_font_montserrat_16);
        }
        if (progress > 100) lv_label_set_text(text, "Update complete, restarting...");
        else lv_label_set_text_fmt(text, "Updating the firmware: %d %%", progress);
        lv_bar_set_value(bar, std::min(progress, 100), LV_ANIM_OFF);
        if (shown < 0) ui_screen_load(screen);
    }
    shown = progress;
}

void timer_callback(lv_timer_t *)
{
    update_tick();
    update_runtime_labels();
    settings_tick();
    wifi_tick();
    midi_tick();
    clock_tick();
    panel_tick();
    step_page_tick();
    panic_tick();
    hotspot_tick();
    battery_tick();
    NoteSurfaceView::tick();
    ui_popup_tick();
}

// ---- Screens, built from the display resolution ----

// Dark bar with a black separator line, as header (line below) or status bar (line above).
void bar_look(lv_obj_t *bar, lv_border_side_t separator)
{
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x181b1f), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, separator, 0);
    lv_obj_set_style_border_color(bar, lv_color_black(), 0);
    lv_obj_set_style_border_width(bar, 2, 0);
    lv_obj_set_style_pad_hor(bar, 6, 0);
    lv_obj_set_style_pad_ver(bar, 2, 0);
}

// The Panic icon, a screaming face with its hands on the cheeks: put together from ovals.
void draw_scream(lv_obj_t *button)
{
    static constexpr struct { int8_t x, y, w, h; uint32_t color; } kOvals[] = { // x, y: offset from the middle
        {0, 0, 50, 54, 0xffd23f},                                     // head
        {-10, -9, 15, 17, 0xffffff}, {10, -9, 15, 17, 0xffffff},      // eyes
        {-9, -8, 6, 7, 0x1a1a1a},    {9, -8, 6, 7, 0x1a1a1a},         // pupils
        {0, 14, 15, 21, 0x5a1a10},                                    // mouth
        {-21, 13, 11, 28, 0xf08c1e}, {21, 13, 11, 28, 0xf08c1e},      // hands
    };
    for (const auto &oval : kOvals) {
        lv_obj_t *part = ui_box(button);
        lv_obj_remove_flag(part, LV_OBJ_FLAG_CLICKABLE); // the tap belongs to the button
        lv_obj_set_size(part, oval.w, oval.h);
        lv_obj_align(part, LV_ALIGN_CENTER, oval.x, oval.y);
        lv_obj_set_style_radius(part, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(part, lv_color_hex(oval.color), 0);
        lv_obj_set_style_bg_opa(part, LV_OPA_COVER, 0);
    }
}

// The icon of the play page: a piece of a keyboard.
void draw_piano(lv_obj_t *button)
{
    const auto part = [button](int32_t x, int32_t y, int32_t w, int32_t h, lv_color_t color) {
        lv_obj_t *obj = ui_box(button);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE); // the tap belongs to the button
        lv_obj_set_size(obj, w, h);
        lv_obj_align(obj, LV_ALIGN_CENTER, x, y);
        lv_obj_set_style_bg_color(obj, color, 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    };
    for (const int x : {-13, 0, 13}) part(x, 0, 12, 34, UI_C_TEXT);
    for (const int x : {-6, 7}) part(x, -7, 8, 20, lv_color_hex(0x15181c));
}

// Sidebar button: an icon, half the sidebar wide.
lv_obj_t *side_button(lv_obj_t *sidebar, const char *icon, lv_event_cb_t action)
{
    lv_obj_t *button = ui_button(sidebar, icon, &lv_font_montserrat_30);
    lv_obj_set_size(button, (kSidebarWidth - 12) / 2, kSideButtonHeight);
    lv_obj_set_style_pad_hor(button, 0, 0);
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

// The first row of the preset table is its heading; the loaded preset is lit.
void draw_preset_row(lv_event_t *e)
{
    lv_draw_task_t *task = lv_event_get_draw_task(e);
    const auto *base = static_cast<lv_draw_dsc_base_t *>(lv_draw_task_get_draw_dsc(task));
    if (base->part != LV_PART_ITEMS) return;
    const bool heading = base->id1 == 0;
    if (!heading && lv_obj_has_state(ui.presets, LV_STATE_PRESSED)) return; // keeps the pressed look readable
    if (!heading && (base->id1 > s_preset_row_count || s_preset_rows[base->id1 - 1] != s_loaded_preset)) {
        // The table's own background has the same colour: drawing it twice costs time while scrolling.
        if (lv_draw_fill_dsc_t *fill = lv_draw_task_get_fill_dsc(task)) fill->opa = LV_OPA_TRANSP;
        return;
    }
    if (lv_draw_fill_dsc_t *fill = lv_draw_task_get_fill_dsc(task)) fill->color = heading ? UI_C_RAISED : lv_color_hex(0x2f2214);
    if (lv_draw_label_dsc_t *label = lv_draw_task_get_label_dsc(task)) label->color = heading ? UI_C_DIM : UI_C_ACCENT;
}

void build_main_screen()
{
    const int32_t middle_height = content_height();
    ui.main = lv_obj_create(nullptr);
    ui_screen_style(ui.main);

    // Header: preset display (a tap opens the preset list, on the page name the page selection)
    // | product name, right-aligned.
    lv_obj_t *header = ui_flex(ui.main, LV_FLEX_FLOW_ROW, 10);
    lv_obj_set_size(header, ui.width, kHeaderHeight);
    bar_look(header, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *lcd = ui_lcd(header);
    lv_obj_set_height(lcd, LV_PCT(100));
    lv_obj_set_flex_grow(lcd, 1);
    lv_obj_add_flag(lcd, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(lcd, action_open_preset_list, LV_EVENT_CLICKED, nullptr);
    lv_obj_set_flex_flow(lcd, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(lcd, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_right(lcd, 0, 0);
    ui.preset = ui_line(lcd, &lv_font_montserrat_28, 0);
    lv_label_set_long_mode(ui.preset, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(ui.preset, 1);
    lv_obj_t *page = ui_box(lcd);
    lv_obj_set_height(page, LV_PCT(100));
    lv_obj_set_style_min_width(page, 120, 0);
    lv_obj_set_style_pad_hor(page, 10, 0);
    lv_obj_set_style_border_side(page, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(page, 1, 0);
    lv_obj_set_style_border_color(page, UI_C_LCD_LINE, 0);
    lv_obj_add_event_cb(page, action_open_pages, LV_EVENT_CLICKED, nullptr);
    ui.page = ui_line(page, &lv_font_montserrat_18, LV_SIZE_CONTENT);
    lv_label_set_long_mode(ui.page, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(ui.page, ui.width * 28 / 100, 0); // about 40 % of the display box
    lv_obj_set_style_text_color(ui.page, lv_color_mix(UI_C_LCD, UI_C_LCD_BG, 160), 0);
    lv_obj_align(ui.page, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_t *brand = ui_label(header, "ESPRESSYNTH " FIRMWARE_VERSION, &lv_font_montserrat_24);
    lv_obj_set_style_text_color(brand, UI_C_ACCENT, 0);
    lv_obj_set_style_text_letter_space(brand, 2, 0);
    lv_obj_add_flag(brand, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(brand, 8);
    lv_obj_add_event_cb(brand, action_open_info, LV_EVENT_CLICKED, nullptr);

    // Sidebar at the right edge: previous/next preset, pages/save, play page/settings, Play/Stop; Panic at the bottom.
    lv_obj_t *sidebar = ui_flex(ui.main, LV_FLEX_FLOW_ROW_WRAP, 4, LV_FLEX_ALIGN_START);
    lv_obj_set_pos(sidebar, ui.width - kSidebarWidth, kHeaderHeight);
    lv_obj_set_size(sidebar, kSidebarWidth, middle_height);
    lv_obj_set_style_pad_all(sidebar, 4, 0);
    side_button(sidebar, LV_SYMBOL_PREV, action_previous_preset);
    side_button(sidebar, LV_SYMBOL_NEXT, action_next_preset);
    side_button(sidebar, LV_SYMBOL_LIST, action_open_pages);
    ui.save = side_button(sidebar, LV_SYMBOL_SAVE, action_save_parameters);
    ui.play = side_button(sidebar, "", action_toggle_play);
    draw_piano(ui.play);
    side_button(sidebar, LV_SYMBOL_SETTINGS, action_open_settings);
    ui.transport = side_button(sidebar, LV_SYMBOL_PLAY, action_transport);
    lv_obj_set_width(ui.transport, LV_PCT(100));
    ui.panic = side_button(sidebar, "", action_panic);
    lv_obj_set_width(ui.panic, LV_PCT(100));
    lv_obj_add_flag(ui.panic, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_align(ui.panic, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(ui.panic, UI_C_PANIC, 0);
    lv_obj_set_style_border_color(ui.panic, lv_color_hex(0x7a1010), 0);
    draw_scream(ui.panic);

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
    ui.search = lv_textarea_create(title_bar);
    lv_obj_set_flex_grow(ui.search, 1);
    lv_textarea_set_one_line(ui.search, true);
    lv_textarea_set_max_length(ui.search, 40);
    lv_textarea_set_placeholder_text(ui.search, "Search presets");
    lv_obj_set_style_text_font(ui.search, &lv_font_montserrat_18, 0);
    lv_obj_add_event_cb(ui.search, action_search_tapped, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(ui.search, action_search_changed, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_t *clear = ui_button(title_bar, LV_SYMBOL_CLOSE, &lv_font_montserrat_18);
    lv_obj_set_size(clear, 56, LV_PCT(100));
    lv_obj_add_event_cb(clear, [](lv_event_t *) { lv_textarea_set_text(ui.search, ""); }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *save_as = ui_button(title_bar, "Save as", &lv_font_montserrat_18);
    lv_obj_set_size(save_as, 110, LV_PCT(100));
    lv_obj_add_event_cb(save_as, action_save_as, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *content = lv_win_get_content(ui.window);
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    ui.presets = lv_table_create(content);
    lv_obj_set_size(ui.presets, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_text_font(ui.presets, &lv_font_montserrat_16, 0);
    lv_obj_set_style_pad_ver(ui.presets, 15, LV_PART_ITEMS); // rows a finger can hit
    lv_obj_add_flag(ui.presets, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    lv_obj_add_event_cb(ui.presets, draw_preset_row, LV_EVENT_DRAW_TASK_ADDED, nullptr);
    lv_obj_add_event_cb(ui.presets, [](lv_event_t *) {
        if (lv_indev_t *finger = lv_indev_active()) lv_indev_get_point(finger, &s_preset_press);
    }, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(ui.presets, action_select_preset, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(ui.presets, [](lv_event_t *) {
        // Only a finger that scrolls the table, not the jump to the top after typing.
        lv_indev_t *finger = lv_indev_active();
        if (finger != nullptr && lv_indev_get_scroll_obj(finger) == ui.presets) hide_search_keys();
    }, LV_EVENT_SCROLL_BEGIN, nullptr);
    PlayPage::Settings settings;
    PlayPage::Settings stored;
    if (ui_play_settings_load(&stored, sizeof(stored))) settings = stored;
    s_play_page.onRename = open_pad_name;
    s_play_page.onStore = [](const PlayPage::Settings &changed) {
        auto *copy = static_cast<PlayPage::Settings *>(heap_caps_malloc(sizeof(changed), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (copy == nullptr) return;
        *copy = changed;
        heap_caps_free(s_play_to_store.exchange(copy));
        request_data(DataKind::PlaySettings);
    };
    s_play_page.build(content, content_width(), middle_height, settings);

    // Below the table, which gets shorter: every match stays in reach, and so does Panic.
    ui.search_keys = lv_keyboard_create(ui.window);
    lv_obj_set_align(ui.search_keys, LV_ALIGN_DEFAULT);
    lv_obj_set_size(ui.search_keys, LV_PCT(100), ui.height * 46 / 100);
    lv_obj_set_style_text_font(ui.search_keys, &lv_font_montserrat_18, 0);
    lv_keyboard_set_textarea(ui.search_keys, ui.search);
    for (const lv_event_code_t code : {LV_EVENT_READY, LV_EVENT_CANCEL})
        lv_obj_add_event_cb(ui.search_keys, [](lv_event_t *) { hide_search_keys(); }, code, nullptr);
    lv_obj_add_flag(ui.search_keys, LV_OBJ_FLAG_HIDDEN);

    // Status bar: info blocks packed from the left.
    lv_obj_t *status = ui_flex(ui.main, LV_FLEX_FLOW_ROW, 6);
    lv_obj_set_pos(status, 0, ui.height - kStatusHeight);
    lv_obj_set_size(status, ui.width, kStatusHeight);
    bar_look(status, LV_BORDER_SIDE_TOP);
    lv_obj_t *tempo = status_column(status, 104);
    ui.bpm = ui_line(tempo, &lv_font_montserrat_12, 104);
    lv_obj_t *volume = status_row(tempo);
    ui.volume_label = ui_label(volume, "Vol:", &lv_font_montserrat_12);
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
    ui.battery = ui_line(status, &lv_font_montserrat_12, 60, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_text_color(ui.battery, UI_C_PANIC, LV_STATE_CHECKED); // almost empty
    lv_obj_add_flag(ui.battery, LV_OBJ_FLAG_HIDDEN);
}

// One settings line: right-aligned caption, then whatever the caller adds.
lv_obj_t *settings_row(lv_obj_t *body, const char *caption)
{
    lv_obj_t *row = ui_flex(body, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t *label = ui_label(row, caption, &lv_font_montserrat_24);
    lv_obj_set_width(label, 170);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
    return row;
}

lv_obj_t *text_field(lv_obj_t *row, uint32_t max_length, const char *placeholder)
{
    lv_obj_t *field = lv_textarea_create(row);
    lv_obj_set_flex_grow(field, 1);
    lv_textarea_set_one_line(field, true);
    lv_textarea_set_max_length(field, max_length);
    lv_textarea_set_placeholder_text(field, placeholder);
    lv_obj_set_style_text_font(field, &lv_font_montserrat_18, 0);
    return field;
}

// For the WiFi page, whose keyboard serves two fields.
lv_obj_t *settings_field(lv_obj_t *row, uint32_t max_length, const char *placeholder)
{
    lv_obj_t *field = text_field(row, max_length, placeholder);
    lv_obj_add_event_cb(field, action_settings_focus, LV_EVENT_FOCUSED, nullptr);
    lv_obj_add_event_cb(field, action_settings_focus, LV_EVENT_CLICKED, nullptr);
    return field;
}

// An empty screen with a title bar. Returns the area below it, `height` high.
lv_obj_t *settings_screen(lv_obj_t *&screen, const char *title, lv_event_cb_t back_action, int32_t height)
{
    screen = lv_obj_create(nullptr);
    ui_screen_style(screen);
    lv_obj_t *title_bar = ui_flex(screen, LV_FLEX_FLOW_ROW, 12);
    lv_obj_set_size(title_bar, ui.width, kTitleBarHeight);
    bar_look(title_bar, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *back = ui_button(title_bar, LV_SYMBOL_LEFT, &lv_font_montserrat_30);
    lv_obj_set_size(back, kBackButtonWidth, LV_PCT(100));
    lv_obj_add_event_cb(back, back_action, LV_EVENT_CLICKED, nullptr);
    ui_label(title_bar, title, &lv_font_montserrat_36);

    lv_obj_t *body = ui_flex(screen, LV_FLEX_FLOW_COLUMN, 8, LV_FLEX_ALIGN_START);
    lv_obj_set_pos(body, 0, kTitleBarHeight);
    lv_obj_set_size(body, ui.width, height);
    lv_obj_set_style_pad_all(body, 12, 0);
    return body;
}

void build_name_screen()
{
    const int32_t keyboard_height = ui.height * 46 / 100;
    lv_obj_t *body = settings_screen(ui.name_page, "Preset name", [](lv_event_t *) { ui_screen_load(ui.main); },
                                     ui.height - kTitleBarHeight - keyboard_height);
    ui.name_heading = lv_obj_get_child(lv_obj_get_child(ui.name_page, 0), 1);
    ui.name_title = ui_line(body, &lv_font_montserrat_18, LV_PCT(100));
    lv_label_set_long_mode(ui.name_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t *row = ui_flex(body, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    ui.name_field = text_field(row, 40, "Name");
    lv_obj_t *ok = ui_button(row, "OK", &lv_font_montserrat_18);
    lv_obj_set_size(ok, 110, 48);
    lv_obj_add_event_cb(ok, action_apply_name, LV_EVENT_CLICKED, nullptr);
    ui.name_message = ui_label(body, "", &lv_font_montserrat_18);
    lv_obj_set_width(ui.name_message, LV_PCT(100));
    lv_obj_set_style_text_color(ui.name_message, UI_C_ACCENT, 0);

    lv_obj_t *keyboard = ui.name_keys = lv_keyboard_create(ui.name_page);
    lv_obj_set_size(keyboard, ui.width, keyboard_height);
    lv_obj_set_style_text_font(keyboard, &lv_font_montserrat_18, 0);
    lv_keyboard_set_textarea(keyboard, ui.name_field);
    lv_obj_add_event_cb(keyboard, action_apply_name, LV_EVENT_READY, nullptr);
}

void build_wifi_screen()
{
    constexpr int32_t kScanWidth = 91;
    const int32_t keyboard_height = ui.height * 46 / 100;
    lv_obj_t *body = settings_screen(ui.wifi, "WiFi", [](lv_event_t *) { ui_screen_load(ui.settings); },
                                     ui.height - kTitleBarHeight - keyboard_height);

    lv_obj_t *status = settings_row(body, "Status:");
    ui.wifi_status = ui_line(status, &lv_font_montserrat_18, 0); // connection and messages
    lv_label_set_long_mode(ui.wifi_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(ui.wifi_status, 1);

    lv_obj_t *network = settings_row(body, "SSID:");
    ui.ssid = settings_field(network, 32, "Network name");
    lv_obj_t *scan = ui_button(network, "Scan", &lv_font_montserrat_16);
    lv_obj_set_size(scan, kScanWidth, 44);
    lv_obj_add_event_cb(scan, action_settings_scan, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *secret = settings_row(body, "Password:");
    ui.password = settings_field(secret, 64, "Password (empty = keep / open network)");
    lv_textarea_set_password_mode(ui.password, true);
    lv_obj_set_size(ui_box(secret), kScanWidth, 1); // both fields end at the Scan button

    ui.keyboard = lv_keyboard_create(ui.wifi); // anchors itself to the bottom edge
    lv_obj_set_size(ui.keyboard, ui.width, keyboard_height);
    lv_obj_set_style_text_font(ui.keyboard, &lv_font_montserrat_18, 0);
    lv_keyboard_set_textarea(ui.keyboard, ui.ssid);
    lv_obj_add_event_cb(ui.keyboard, action_settings_apply_wifi, LV_EVENT_READY, nullptr);
}

void build_midi_screen()
{
    lv_obj_t *body = settings_screen(ui.midi_page, "Global MIDI Controls", [](lv_event_t *) {
        ui_global_midi_learn(-1);
        ui_screen_load(ui.settings);
    }, ui.height - kTitleBarHeight);
    lv_obj_t *hint = ui_line(body, &lv_font_montserrat_16, LV_PCT(100));
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_height(hint, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(hint, UI_C_DIM, 0);
    lv_label_set_text(hint, "For the whole device, whatever preset is loaded. Tap Learn, then move the controller.");

    const auto new_row = [body](const char *caption) {
        lv_obj_t *row = ui_flex(body, LV_FLEX_FLOW_ROW, 8);
        lv_obj_set_size(row, LV_PCT(100), 56);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_width(ui_label(row, caption, &lv_font_montserrat_18), 160);
        return row;
    };
    static constexpr const char *kCaptions[UI_MIDI_TARGETS] = {"Previous Preset", "Next Preset", "Master Tempo",
                                                               "Master Volume"};
    for (int i = 0; i < UI_MIDI_TARGETS; ++i) {
        lv_obj_t *row = new_row(kCaptions[i]);
        MidiRow &controls = s_midi_rows[i];
        controls.binding = ui_line(row, &lv_font_montserrat_18, 0);
        lv_label_set_long_mode(controls.binding, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_flex_grow(controls.binding, 1);
        const auto button = [row, i](const char *text, lv_event_cb_t action) {
            lv_obj_t *obj = ui_button(row, text, &lv_font_montserrat_18);
            lv_obj_set_size(obj, 110, 48);
            lv_obj_add_event_cb(obj, action, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            return obj;
        };
        controls.learn = button("Learn", [](lv_event_t *e) {
            const auto target = static_cast<int>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
            ui_global_midi_learn(lv_obj_has_state(s_midi_rows[target].learn, LV_STATE_CHECKED) ? -1 : target);
            midi_tick();
        });
        controls.clear = button("Clear", [](lv_event_t *e) {
            ui_global_midi_clear(static_cast<int>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e))));
            midi_tick();
        });
    }

    lv_obj_t *volume = new_row("Volume");
    s_midi_volume = lv_slider_create(volume);
    lv_obj_set_flex_grow(s_midi_volume, 1);
    lv_obj_set_height(s_midi_volume, 16);
    lv_obj_set_ext_click_area(s_midi_volume, 20);
    lv_obj_set_style_pad_column(volume, 20, 0); // room for the knob at both ends
    lv_obj_add_event_cb(s_midi_volume, action_midi_volume, LV_EVENT_ALL, nullptr);
    s_midi_volume_value = ui_line(volume, &lv_font_montserrat_18, 60);
}

void build_panel_screen()
{
    lv_obj_t *body = settings_screen(ui.panel_page, "Panel", [](lv_event_t *) { ui_screen_load(ui.settings); },
                                     ui.height - kTitleBarHeight);
    lv_obj_t *hint = ui_line(body, &lv_font_montserrat_16, LV_PCT(100));
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_height(hint, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(hint, UI_C_DIM, 0);
    lv_label_set_text(hint, "Assign: then tap a control, saved with the preset. Pins and functions: in the browser, "
                            "Settings > Hardware > Controls.");
    for (int i = 0; i < panel::kElements; ++i) {
        PanelRow &controls = s_panel_rows[i];
        lv_obj_t *row = ui_flex(body, LV_FLEX_FLOW_ROW, 8);
        lv_obj_set_size(row, LV_PCT(100), 56);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        controls.row = row;
        controls.name = ui_line(row, &lv_font_montserrat_18, 220);
        lv_label_set_long_mode(controls.name, LV_LABEL_LONG_MODE_DOTS);
        controls.use = ui_line(row, &lv_font_montserrat_18, 0);
        lv_label_set_long_mode(controls.use, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_flex_grow(controls.use, 1);
        const auto button = [row, i](const char *text, lv_event_cb_t action) {
            lv_obj_t *obj = ui_button(row, text, &lv_font_montserrat_18);
            lv_obj_set_size(obj, 110, 48);
            lv_obj_add_event_cb(obj, action, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<uintptr_t>(i + 1)));
            return obj;
        };
        controls.assign = button("Assign", [](lv_event_t *e) {
            start_assigning(static_cast<int>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e))));
        });
        controls.clear = button("Clear", [](lv_event_t *e) {
            ui_panel_clear(static_cast<int>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e))));
        });
    }
}

void build_clock_screen()
{
    lv_obj_t *body = settings_screen(ui.clock_page, "MIDI & Clock", [](lv_event_t *) { ui_screen_load(ui.settings); },
                                     ui.height - kTitleBarHeight);
    lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    struct Line {
        UiMidiSwitch which;
        const char *caption, *hint;
    };
    static constexpr Line kLines[] = {
        {UI_MIDI_EXTERNAL_CLOCK, "External clock", "Tempo, start and stop come from incoming MIDI clock"},
        {UI_MIDI_SEND_CLOCK, "Send clock", "MIDI clock with start and stop to everything connected"},
        {UI_MIDI_SEND_PLAYED, "Send played notes", "From the Play page, the pads and the browser keyboard"},
        {UI_MIDI_THRU, "MIDI thru", "Incoming notes go on to the other connections"},
        {UI_MIDI_CC_FEEDBACK, "CC feedback", "Learned values back to the controllers. Some keyboards crash from it"},
        {UI_MIDI_PROGRAM_CHANGE, "Program Change", "Loads the preset with that program number"},
        {UI_MIDI_COMPUTER_PORT, "USB port as MIDI", "For a computer, instead of console and flashing. After a restart"},
    };
    for (const Line &line : kLines) {
        if (line.which == UI_MIDI_COMPUTER_PORT && !ui_midi_has_computer_port()) continue;
        lv_obj_t *row = ui_flex(body, LV_FLEX_FLOW_ROW, 16);
        lv_obj_set_size(row, LV_PCT(100), 48);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t *control = lv_switch_create(row);
        lv_obj_set_size(control, 60, 30);
        lv_obj_set_ext_click_area(control, 9);
        s_midi_switches[line.which] = control;
        lv_obj_add_event_cb(control, [](lv_event_t *e) {
            const auto which = static_cast<UiMidiSwitch>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
            ui_midi_switch_set(which, lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED));
            clock_tick();
        }, LV_EVENT_VALUE_CHANGED, reinterpret_cast<void *>(static_cast<uintptr_t>(line.which)));
        lv_obj_set_width(ui_label(row, line.caption, &lv_font_montserrat_18), 190);
        lv_obj_t *hint = ui_line(row, &lv_font_montserrat_14, 0);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_height(hint, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(hint, 1);
        lv_obj_set_style_text_color(hint, UI_C_DIM, 0);
        lv_label_set_text(hint, line.hint);
        if (line.which != UI_MIDI_PROGRAM_CHANGE) continue;
        const auto step = [row](const char *symbol, intptr_t by) {
            lv_obj_t *button = ui_button(row, symbol, &lv_font_montserrat_18);
            lv_obj_set_size(button, 52, 44);
            lv_obj_add_event_cb(button, [](lv_event_t *e) {
                const int step = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                ui_midi_program_channel_set((ui_midi_program_channel() + step + 17) % 17); // 0 = all, 1..16
                clock_tick();
            }, LV_EVENT_CLICKED, reinterpret_cast<void *>(by));
        };
        step(LV_SYMBOL_MINUS, -1);
        s_program_channel = ui_line(row, &lv_font_montserrat_18, 70, LV_TEXT_ALIGN_CENTER);
        step(LV_SYMBOL_PLUS, 1);
    }
    s_restart = ui_button(body, "", &lv_font_montserrat_18);
    lv_obj_set_size(s_restart, 300, 48);
    lv_obj_add_event_cb(s_restart, [](lv_event_t *) {
        // The second tap within three seconds does it.
        if (lv_obj_has_state(s_restart, LV_STATE_CHECKED)) {
            ui_restart(port_unchanged());
            return;
        }
        lv_obj_add_state(s_restart, LV_STATE_CHECKED);
        lv_timer_t *timer = lv_timer_create([](lv_timer_t *) { lv_obj_remove_state(s_restart, LV_STATE_CHECKED); }, 3000, nullptr);
        lv_timer_set_repeat_count(timer, 1);
    }, LV_EVENT_CLICKED, nullptr);
}

void build_display_screen()
{
    lv_obj_t *body = settings_screen(ui.display_page, "Display", [](lv_event_t *) { ui_screen_load(ui.settings); },
                                     ui.height - kTitleBarHeight);
    lv_obj_set_style_pad_row(body, 24, 0);
    if (ui_brightness() >= 0) {
        lv_obj_t *row = settings_row(body, "Brightness:");
        ui.brightness = lv_slider_create(row);
        lv_slider_set_range(ui.brightness, 5, 100);
        lv_obj_set_flex_grow(ui.brightness, 1);
        lv_obj_set_height(ui.brightness, 16);
        lv_obj_set_ext_click_area(ui.brightness, 20);
        lv_obj_set_style_pad_column(row, 20, 0); // room for the knob at both ends
        lv_obj_add_event_cb(ui.brightness, action_brightness, LV_EVENT_ALL, nullptr);
        ui.brightness_value = ui_line(row, &lv_font_montserrat_18, 60);
    }
    lv_obj_t *row = settings_row(body, "Dim after:");
    lv_obj_set_style_pad_column(row, 20, 0);
    const auto step = [row](const char *symbol, intptr_t by) {
        lv_obj_t *button = ui_button(row, symbol, &lv_font_montserrat_18);
        lv_obj_set_size(button, 64, 48);
        lv_obj_add_event_cb(button, action_dim_step, LV_EVENT_CLICKED, reinterpret_cast<void *>(by));
    };
    step(LV_SYMBOL_MINUS, -1);
    ui.dim_after = ui_line(row, &lv_font_montserrat_18, 80, LV_TEXT_ALIGN_CENTER);
    step(LV_SYMBOL_PLUS, 1);
}

// Overview: what is set with one tap, then a button for every topic of its own.
void build_settings_screen()
{
    lv_obj_t *body = settings_screen(ui.settings, "Settings", action_close_settings, ui.height - kTitleBarHeight);
    lv_obj_set_style_pad_row(body, 24, 0);
    lv_obj_t *autosave = settings_row(body, "Autosave:");
    ui.autosave = lv_switch_create(autosave);
    lv_obj_set_size(ui.autosave, 60, 30);
    lv_obj_add_event_cb(ui.autosave, action_autosave_changed, LV_EVENT_VALUE_CHANGED, nullptr);
    ui.show_panic = lv_switch_create(settings_row(body, "Panic button:"));
    lv_obj_set_size(ui.show_panic, 60, 30);
    lv_obj_add_event_cb(ui.show_panic, [](lv_event_t *) {
        ui_panic_visible_set(lv_obj_has_state(ui.show_panic, LV_STATE_CHECKED));
    }, LV_EVENT_VALUE_CHANGED, nullptr);

    lv_obj_t *topics = ui_flex(body, LV_FLEX_FLOW_ROW_WRAP, 12);
    lv_obj_set_size(topics, LV_PCT(100), LV_SIZE_CONTENT);
    const auto topic = [topics](const char *text, lv_event_cb_t action) {
        lv_obj_t *button = ui_button(topics, text, &lv_font_montserrat_24);
        lv_obj_set_size(button, 244, 80);
        lv_obj_add_event_cb(button, action, LV_EVENT_CLICKED, nullptr);
        return button;
    };
    // Shown by the ticks while there is something to do.
    const auto hidden_topic = [topic](const char *text, lv_event_cb_t action) {
        lv_obj_t *button = topic(text, action);
        lv_obj_add_flag(button, LV_OBJ_FLAG_HIDDEN);
        return button;
    };
    if (ui_wifi_available()) {
        build_wifi_screen();
        topic(LV_SYMBOL_WIFI "  WiFi", action_open_wifi);
    }
    if (ui_ble_available()) topic(LV_SYMBOL_BLUETOOTH "  Bluetooth", action_open_ble);
    if (UiGlobalMidi midi; ui_global_midi_state(&midi)) {
        build_midi_screen();
        topic(LV_SYMBOL_AUDIO "  MIDI Controls", action_open_midi);
        build_clock_screen();
        topic(LV_SYMBOL_LOOP "  MIDI & Clock", action_open_clock);
    }
    if (ui_dim_after() >= 0) {
        build_display_screen();
        topic(LV_SYMBOL_EYE_OPEN "  Display", action_open_display);
    }
    build_panel_screen();
    ui.panel_topic = hidden_topic(LV_SYMBOL_SETTINGS "  Panel", action_open_panel);
    ui.record = hidden_topic(LV_SYMBOL_SD_CARD "  Record", action_record);
    ui.hotspot = hidden_topic(LV_SYMBOL_WIFI "  Hotspot", action_open_hotspot);
    ui.access = hidden_topic(LV_SYMBOL_KEYBOARD "  Password", action_open_access);
    ui.crash = hidden_topic(LV_SYMBOL_WARNING "  Last crash", action_open_crash);
}

} // namespace

extern "C" void ui_step_page(int direction) { s_page_step.fetch_add(direction); }

extern "C" bool ui_display_info(UiDisplayInfo *info)
{
    if (info == nullptr || ui.width == 0) return false; // no display, or it is not up yet
    *info = {};
    info->width = static_cast<uint16_t>(ui.width);
    info->height = static_cast<uint16_t>(ui.height);
    info->content_width = static_cast<uint16_t>(content_width());
    info->content_height = static_cast<uint16_t>(content_height());
    static_assert(std::size(kUiFonts) <= UI_FONT_CAPACITY);
    for (const UiFont &font : kUiFonts) info->fonts[info->font_count++] = font.size;
    return true;
}

namespace Feature::TouchUI {

void init()
{
    s_data_requests = xQueueCreate(kDataKinds, sizeof(DataRequest));
    s_data_results = xQueueCreate(kDataKinds, sizeof(DataResult));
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
    s_page_view.onNavigate = navigate_to_page;
    UiWidgetViewCard::onDoubleTap = [](const UiWidgetViewCard &card) { s_page_view.openZoom(card); };
    build_main_screen();
    build_settings_screen();
    build_name_screen();
    ui_screen_load(ui.main);
    s_knob_overlay.warmup();
    action_back_to_main(nullptr);
    // Populate caches while the startup splash is still visible.
    s_timer = lv_timer_create(timer_callback, 33, nullptr);
}

int touch_points(const TouchPoint *points, int count)
{
    return NoteInput::get().locked([&](NotePlayer &player) { return player.touch(points, count); });
}

bool notes_playable() { return NoteInput::get().playable.load(std::memory_order_relaxed); }

void show_preset_list()
{
    const UiStripRedraw strips(ui.window);
    lv_obj_t *table = ui.presets;
    if (lv_textarea_get_text(ui.search)[0] != '\0') lv_textarea_set_text(ui.search, "");
    const bool requested = request_data(DataKind::Presets); // cached rows stay until it is there
    if (!s_presets_ready) {
        lv_table_set_row_count(table, 1);
        lv_table_set_column_count(table, 1);
        lv_table_set_column_width(table, 0, content_width());
        lv_table_set_cell_value(table, 0, 0, requested ? "Loading presets..." : "Could not load the presets");
    }
    s_presets_open = true;
    show_window_content();
    lv_obj_remove_state(ui.search, LV_STATE_FOCUSED); // LVGL focuses the first field on its own
    s_reveal_preset[0] = '\0';
    s_reveal_loaded = true;
    reveal_preset();
}

void start()
{
    // On the LVGL task: the caller draws the first frame on the main task, whose stack is too small to draw the hint too.
    lv_async_call([](void *) { show_crash_hint(); }, nullptr);
    if (s_timer != nullptr) return;
    update_runtime_labels();
    s_timer = lv_timer_create(timer_callback, 33, nullptr);
}

} // namespace Feature::TouchUI
