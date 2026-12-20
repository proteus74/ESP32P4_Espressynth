#pragma once

#include <stddef.h>
#include <stdint.h>
#include "features/synth/KnobActivity.h"

#define UI_PRESET_CAPACITY 32

typedef struct UiSynthStatus {
    float audio_core_load;
    float master_clock_bpm;
    float master_volume; // 0..1, DeviceSettings volume
    uint16_t active_voices;
    uint16_t maximum_voices;
    uint16_t preset_number;
    uint16_t preset_count;
    uint32_t underruns;
    uint32_t preset_change_sequence;
    char preset_name[64];
    char midi_name[32];
} UiSynthStatus;

typedef struct UiPresetEntry {
    char file_name[64];
    char display_name[64];
    char description[96];
    char author[48];
} UiPresetEntry;

typedef struct UiPresetList {
    uint16_t count;
    UiPresetEntry entries[UI_PRESET_CAPACITY];
} UiPresetList;

#define UI_TAB_CAPACITY 65

// Page tabs of the active preset, in the browser's tab-bar order.
typedef struct UiTabList {
    uint16_t count;
    char ids[UI_TAB_CAPACITY][32];
    char titles[UI_TAB_CAPACITY][64];
} UiTabList;

#define UI_PAGE_CONTROL_CAPACITY 64

// One Knob/Button control (active layer only) of a preset page, as shown on the touch screen.
typedef struct UiPageControl {
    char widget_id[24];
    char widget_label[48];
    char name[48];
    uint8_t control_index; // layer-adjusted index, as the engine's knobIndex/buttonIndex - 1
    bool is_button;
    bool switch_mode;      // Button: toggles instead of momentary
    bool was_above;        // Button: pressed/on state
    uint8_t list_index;    // Button: current value-list entry
    uint8_t list_count;    // Button: value-list length (>= 2 = list mode)
    uint8_t raw;           // Knob: 0..127
    float value;           // Knob: mapped value, Button: current output
    int32_t ui_x;
    int32_t ui_y;
} UiPageControl;

typedef struct UiPageControls {
    uint16_t count;
    UiPageControl controls[UI_PAGE_CONTROL_CAPACITY];
} UiPageControls;

#ifdef __cplusplus
extern "C" {
#endif

bool ui_synth_status(UiSynthStatus *status);
bool ui_list_tabs(UiTabList *list);
bool ui_list_page_controls(const char *page_id, UiPageControls *out);
bool ui_send_control_param(const char *widget_id, bool is_button, uint8_t control_index, const char *key, float value);
bool ui_read_knob_activity(KnobActivity *activity);
bool oled_read_knob_activity(KnobActivity *activity);
void ui_network_ip(char *out, size_t out_size);
bool ui_list_presets(UiPresetList *list);
bool ui_synth_load_preset(const char *name);
void ui_synth_panic(void);
void ui_synth_step_preset(int direction);

// Settings page and Save button (800x480 layout). Autosave is DeviceSettings.h's paramAutosave.
bool ui_autosave_get(void);
void ui_autosave_set(bool on);
// Stores the Knob/Button changes made since the last save with the current preset
// (ParamJournal.hpp). False when nothing had changed.
bool ui_save_parameters(void);

#define UI_WIFI_SCAN_CAPACITY 20
typedef struct UiWifiNetwork {
    char ssid[33];
    int8_t rssi;
    bool secured;
} UiWifiNetwork;
typedef struct UiWifiScan {
    uint16_t count;
    UiWifiNetwork networks[UI_WIFI_SCAN_CAPACITY];
} UiWifiScan;
bool ui_wifi_available(void);                         // firmware built with Wi-Fi
void ui_wifi_configured_ssid(char *out, size_t out_size);
void ui_wifi_status(char *out, size_t out_size);      // one line for the status label
// Saves and applies the station settings; an empty password with the already configured SSID
// keeps the stored password. The (re)connect runs in the background.
bool ui_wifi_apply(const char *ssid, const char *password);
bool ui_wifi_scan_start(void);
int ui_wifi_scan_poll(UiWifiScan *out);              // 0 = running, 1 = done (out filled), -1 = failed

#ifdef __cplusplus
}
#endif

namespace Feature::TouchUI {
void init();
void start();
void show_preset_list();
}
