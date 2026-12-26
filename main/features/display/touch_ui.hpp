#pragma once

#include <stddef.h>
#include <stdint.h>
#include "features/synth/KnobActivity.h"
#include "features/synth/WidgetView.h"
#include "NotePlayer.h"
#include "Panel.h"

#define UI_PRESET_CAPACITY 256

typedef struct UiSynthStatus {
    float audio_core_load;
    float master_clock_bpm;
    bool transport_running, clock_missing; // Play/Stop | external clock chosen, but none arrives
    float master_volume; // 0..1, DeviceSettings volume
    int8_t tempo_direction, volume_direction; // 1 up, -1 down: where the learned controller has to go (SoftTakeover.h)
    uint16_t active_voices;
    uint16_t maximum_voices;
    uint16_t preset_number;
    uint16_t preset_count;
    uint32_t underruns;
    uint32_t preset_change_sequence;
    char preset_name[64];
    char midi_name[32];
} UiSynthStatus;

// Entry 0 is the unnamed preset ("" as file_name), then the others in alphabetical order.
typedef struct UiPresetEntry {
    char file_name[64];
    char description[96];
    char author[48];
} UiPresetEntry;

typedef struct UiPresetList {
    uint16_t count;
    uint16_t omitted; // presets beyond UI_PRESET_CAPACITY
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
#define UI_PAGE_VIEW_CAPACITY 16 // = WidgetView::kMaxWatched

typedef enum UiControlKind {
    UI_CONTROL_KNOB, UI_CONTROL_BUTTON, UI_CONTROL_UPDOWN, UI_CONTROL_VU,
    // Only in a page layout, content from ui_read_widget_view():
    UI_CONTROL_GRID,     // Pattern Sequencer
    UI_CONTROL_STEPS,    // Step Arpeggiator
    UI_CONTROL_ENVELOPE  // ADSR, Envelope
} UiControlKind;

// One control of a preset page as shown on the touch screen: a Knob/Button control (active layer
// only), an Up/Down button or a VU meter (the last one only in a page layout).
typedef struct UiPageControl {
    char widget_id[24];
    char widget_label[48];
    char name[48];
    uint8_t control_index; // layer-adjusted index, as the engine's knobIndex/buttonIndex - 1
    uint8_t kind;          // UiControlKind
    bool switch_mode;      // Button: toggles instead of momentary
    bool was_above;        // Button: pressed/on state
    uint8_t list_index;    // Button, Up/Down: current value-list entry
    uint8_t list_count;    // Button, Up/Down: value-list length (>= 2 = list mode)
    uint8_t raw;           // Knob: 0..127
    float value;           // Knob: mapped value, Button, Up/Down: current output
    float min, max, step;  // Up/Down: range; VU meter: max = volts at 0 dB
    int32_t ui_x;
    int32_t ui_y;
} UiPageControl;

#define UI_LAYOUT_ITEM_CAPACITY 96
#define UI_LAYOUT_COLOR_DEFAULT UINT32_MAX

typedef enum UiLayoutKind { UI_LAYOUT_CONTROL, UI_LAYOUT_LABEL, UI_LAYOUT_NAV, UI_LAYOUT_BOX, UI_LAYOUT_NOTES } UiLayoutKind;

typedef enum UiNamePosition { UI_NAME_BOTTOM, UI_NAME_TOP, UI_NAME_NONE } UiNamePosition;

// One element of a page layout drawn in the web editor ("lcdLayouts" of the preset), in pixels
// of the page area.
typedef struct UiLayoutItem {
    uint8_t kind;        // UiLayoutKind
    uint8_t control;     // Control: index into UiPageControls::controls; Notes: into notes
    uint8_t font;        // Montserrat size of the name / text
    uint8_t value_font;  // Control: size of the values
    uint8_t align;       // Label: 0 left, 1 centre, 2 right
    uint8_t name_pos;    // Control: UiNamePosition
    bool fader;          // Knob: mixing desk fader instead of a bar
    bool show_value;     // Control
    bool background;     // Control: card behind it; Box: filled
    bool playhead;       // Grid, Steps: marks the step played last; Envelope: the sounding note
    uint8_t border;      // Box: frame width
    uint8_t radius;      // Box
    int16_t x, y, w, h;
    uint32_t color;      // 0xRRGGBB or UI_LAYOUT_COLOR_DEFAULT
    uint32_t text_color; // Box: frame color
    char text[48];       // Label, Nav
    char target[32];     // Nav: page id
} UiLayoutItem;

#define UI_LAYOUT_NOTES_CAPACITY 4

// A keyboard or pads.
typedef struct UiLayoutNotes {
    NoteSurface surface;
    PadName names[NoteSurface::kMaxPads]; // empty: the note
} UiLayoutNotes;

typedef struct UiPageControls {
    uint16_t count;
    UiPageControl controls[UI_PAGE_CONTROL_CAPACITY + UI_PAGE_VIEW_CAPACITY]; // sequencers and envelopes come last
    bool has_layout; // false: cards in rows, true: only `items`
    uint16_t item_count;
    UiLayoutItem items[UI_LAYOUT_ITEM_CAPACITY];
    uint8_t notes_count;
    UiLayoutNotes notes[UI_LAYOUT_NOTES_CAPACITY];
} UiPageControls;

#define UI_FONT_CAPACITY 12

typedef struct UiDisplayInfo {
    uint16_t width, height;
    uint16_t content_width, content_height; // page area
    uint8_t font_count;
    uint8_t fonts[UI_FONT_CAPACITY];
} UiDisplayInfo;

#ifdef __cplusplus
extern "C" {
#endif

bool ui_synth_status(UiSynthStatus *status);
bool ui_list_tabs(UiTabList *list);
bool ui_list_page_controls(const char *page_id, UiPageControls *out);
bool ui_send_control_param(const char *widget_id, uint8_t kind, uint8_t control_index, const char *key, float value);
float ui_vu_level(const char *widget_id); // RMS volts
void ui_watch_widgets(const char *const *widget_ids, uint8_t count); // slot of ui_read_widget_view() = position here
bool ui_read_widget_view(uint8_t slot, const char *widget_id, WidgetView *out, uint32_t *sequence); // true = newer copy
bool ui_display_info(UiDisplayInfo *info); // false: no touch UI on this device
// A preset was saved with changed page layouts but without a graph rebuild: the touch UI reloads.
void ui_layout_changed(void);
uint32_t ui_layout_sequence(void);
bool ui_read_knob_activity(KnobActivity *activity);
bool oled_read_knob_activity(KnobActivity *activity);
void ui_network_ip(char *out, size_t out_size);
void ui_network_address(char *out, size_t out_size); // "espressynth.local", "" = none

// Program numbers 1..128 of the presets (program_table.hpp), 0 = none. The file is written later.
int ui_preset_program(const char *name);
bool ui_program_owner(int number, char *out, size_t out_size);
void ui_preset_program_set(const char *name, int number); // takes the number away from another preset
uint32_t ui_preset_programs_sequence(void);

// What ended the last run, if that was not on purpose (crash_report.hpp).
typedef struct UiCrash {
    bool fresh; // it was the run right before this one
    char title[48], detail[128], facts[160];
} UiCrash;
bool ui_crash_report(UiCrash *out); // false: nothing to report. out may be NULL
bool ui_list_presets(UiPresetList *list);
bool ui_synth_load_preset(const char *name);
bool ui_safe_start(void); // nothing is loaded, see SafeStart.h

// Preset files. ui_preset_action() writes to flash (the output is muted meanwhile): not on the
// LVGL task.
typedef enum UiPresetAction { UI_PRESET_SAVE_AS, UI_PRESET_RENAME, UI_PRESET_DUPLICATE, UI_PRESET_DELETE } UiPresetAction;
typedef enum UiPresetResult {
    UI_PRESET_OK, UI_PRESET_INVALID_NAME, UI_PRESET_NOT_FOUND, UI_PRESET_NAME_TAKEN, UI_PRESET_STORAGE_FULL, UI_PRESET_FAILED
} UiPresetResult;
typedef struct UiPresetRequest {
    UiPresetAction action;
    char name[64];     // all but Save as: the preset, "" = the unnamed one
    char new_name[64]; // Save as, Rename: wanted; Duplicate: the name the copy got
    bool overwrite;    // Save as: replace a preset of that name
    UiPresetResult result;
} UiPresetRequest;
void ui_preset_action(UiPresetRequest *request);
void ui_preset_free_name(const char *name, char *out, size_t out_size); // next free name for a copy
uint32_t ui_preset_names_sequence(void); // counts up when presets are added, renamed or deleted
void ui_synth_panic(void);
void ui_send_midi(uint8_t status, uint8_t data1, uint8_t data2); // as from a connected keyboard; never blocks
// Settings of the play page, for the whole device. Storing takes over `data` (heap_caps allocation).
bool ui_play_settings_load(void *data, size_t size);
void ui_play_settings_store(char *data, size_t size);
uint16_t ui_scale_mask(uint8_t scale); // bit n = n semitones above the root, as in the Quantizer
int ui_update_progress(void); // firmware update from the browser: -1 = none, 0..100 %, above = restarting
void ui_synth_step_preset(int direction);

// Play/Stop and the switches of the MIDI & Clock page (features/midi/midi_settings.hpp).
typedef enum {
    UI_MIDI_COMPUTER_PORT, UI_MIDI_EXTERNAL_CLOCK, UI_MIDI_SEND_CLOCK, UI_MIDI_SEND_PLAYED, UI_MIDI_THRU,
    UI_MIDI_CC_FEEDBACK, UI_MIDI_PROGRAM_CHANGE, UI_MIDI_SWITCHES
} UiMidiSwitch;
void ui_transport_run(bool run);
uint8_t ui_midi_switches(void); // bit n = UiMidiSwitch n is on
void ui_midi_switch_set(UiMidiSwitch which, bool on);
int ui_midi_program_channel(void); // 0 = all, 1..16
void ui_midi_program_channel_set(int channel);
bool ui_midi_has_computer_port(void);
bool ui_midi_computer_port_active(void); // what this start uses
void ui_restart(bool for_flashing);      // for_flashing: the USB port is the console for one start

// Settings page and Save button (800x480 layout). Autosave is DeviceSettings.h's paramAutosave.
bool ui_autosave_get(void);
void ui_autosave_set(bool on);
bool ui_panic_visible(void); // Panic button in the sidebar (DeviceSettings.h showPanic)
void ui_panic_visible_set(bool on);
// Stores the Knob, Button and Up/Down changes made since the last save with the current preset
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
// Setup hotspot: false = closed. The buffers may be null to only ask; password "" = open hotspot.
bool ui_hotspot(char *ssid, size_t ssid_size, char *password, size_t password_size);
bool ui_device_password_set(void);   // the browser asks for a password (features/web/guard.hpp)
void ui_device_password_clear(void);

int ui_brightness(void);                        // 5..100 percent, -1 = the board cannot
void ui_brightness_set(int percent, bool final); // final = finger lifted: save it
int ui_dim_after(void);                         // minutes without a touch, 0 = never, -1 = the board cannot
void ui_dim_after_set(int minutes);

typedef struct UiBattery {
    uint8_t percent;
    bool charging; // or full, on the charger
} UiBattery;
bool ui_battery_read(UiBattery *out); // false = none. Reads over I2C: not on the LVGL task

// Recording of the output to the SD card (features/recording).
typedef struct UiRecord {
    bool available, recording;
    uint32_t seconds;
} UiRecord;
void ui_record_state(UiRecord *out);
bool ui_record_toggle(void); // false = could not be started

bool ui_wifi_available(void);                         // firmware built with Wi-Fi
void ui_wifi_configured_ssid(char *out, size_t out_size);
void ui_wifi_status(char *out, size_t out_size);      // one line for the status label
// Saves and applies the station settings; an empty password with the already configured SSID
// keeps the stored password. The (re)connect runs in the background.
bool ui_wifi_apply(const char *ssid, const char *password);
bool ui_wifi_scan_start(void);
int ui_wifi_scan_poll(UiWifiScan *out);              // 0 = running, 1 = done (out filled), -1 = failed

// Bluetooth LE devices, as in the web UI's Bluetooth dialog.
#define UI_BLE_CAPACITY 24
typedef struct UiBleDevice {
    char mac[18];
    char name[32]; // empty: the device does not tell
    char device_class[16]; // "MIDI", "HID" or empty
    bool known, connected, autoconnect; // known: connected to at least once
} UiBleDevice;
typedef struct UiBleState { // compared bytewise
    bool ready, scanning, connecting;
    uint8_t count;
    UiBleDevice devices[UI_BLE_CAPACITY]; // known ones first, then those found by the last scan
} UiBleState;
typedef enum { UI_BLE_SCAN, UI_BLE_CONNECT, UI_BLE_DISCONNECT, UI_BLE_AUTO_ON, UI_BLE_AUTO_OFF, UI_BLE_FORGET } UiBleAction;
bool ui_ble_available(void); // firmware built with Bluetooth
void ui_ble_state(UiBleState *out);
bool ui_ble_action(UiBleAction action, const char *mac); // only starts it: watch the state

// Global MIDI Controls (settings page): controllers for the whole device, independent of the preset.
enum { UI_MIDI_PREV, UI_MIDI_NEXT, UI_MIDI_TEMPO, UI_MIDI_VOLUME, UI_MIDI_TARGETS };
typedef struct UiGlobalMidi {
    int16_t cc[UI_MIDI_TARGETS]; // -1 = not learned
    int16_t channel[UI_MIDI_TARGETS]; // 0-15
    int learning; // target waiting for a controller, -1 = none
    uint8_t panel[UI_MIDI_TARGETS]; // number of the panel element with this function, 0 = none
    float volume; // master volume, 0..1
} UiGlobalMidi;
bool ui_global_midi_state(UiGlobalMidi *out); // false = firmware built without the synth
void ui_global_midi_learn(int target);        // -1 = stop waiting
void ui_global_midi_clear(int target);
void ui_master_volume_set(float volume, bool final); // final = finger lifted: save it

// Panel elements (features/panel): encoders, buttons and pots wired to the board.
typedef struct UiPanelElement {
    bool exists, turns, presses, pot;
    bool turn_learned, press_learned; // in the loaded preset
    char name[24];
    const char *turn_function;  // device-wide function, nullptr = none
    const char *press_function;
    bool automatic; // moves the open page's controls when nothing else is set
} UiPanelElement;
bool ui_panel_elements(UiPanelElement *out); // panel::kElements entries; false = there is none
bool ui_panel_page(const panel::Page *page); // the controls now on the display; false = not taken over yet
bool ui_panel_assignment(panel::Assignment *out, uint32_t *sequence); // false = nothing new since `sequence`
void ui_panel_learn(const char *widget_id, uint8_t index, int element); // index into WidgetSlot::panel
void ui_panel_clear(int element); // 1..16: in the loaded preset
void ui_step_page(int direction); // any task: next (1) or previous (-1) page of the display

#ifdef __cplusplus
}
#endif

namespace Feature::TouchUI {
void init();
void start();
void show_preset_list();

// The touch task hands over all fingers here. They play what is on the display; returned is the
// index of the one that operates the other controls, -1 = none.
using TouchPoint = NotePlayer::Point;
constexpr int kMaxTouchPoints = NotePlayer::kMaxFingers;
int touch_points(const TouchPoint *points, int count);
bool notes_playable(); // a keyboard or pads are on the display
}
