#include "app_events.hpp"
#include "app_startup.hpp"
#include "features/display/touch_ui.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "cJSON.h"
#include "features/synth/SafeStart.h"
#include "features/update/app_info.h"
#include "version.h"
#include "esp_heap_caps.h"
#if defined(CONFIG_APP_ENABLE_SYNTH)
    #include "features/synth/preset_actions.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <vector>

#if defined(CONFIG_APP_ENABLE_COPROCESSOR_OTA)
    #include "eh_common_fw_version.h"
    #define APP_STRINGIFY_(x) #x
    #define APP_STRINGIFY(x) APP_STRINGIFY_(x)
    #define APP_HOSTED_VERSION \
        APP_STRINGIFY(PROJECT_VERSION_MAJOR_1) "." APP_STRINGIFY(PROJECT_VERSION_MINOR_1) "." APP_STRINGIFY(PROJECT_VERSION_PATCH_1)
#else
    #define APP_HOSTED_VERSION ""
#endif

// At a fixed place in the image, see app_info.h.
extern const AppInfo kAppInfo __attribute__((used, section(".rodata_custom_desc"))) = {
    {'E', 'S', 'Y', 'N', 'A', 'P', 'P', '1'},
    FIRMWARE_VERSION,
    CONFIG_APP_BOARD_ID,
#if defined(CONFIG_ESP32P4_SELECTS_REV_LESS_V3)
    "v1",
#else
    "v3",
#endif
    APP_HOSTED_VERSION,
};

#if defined(CONFIG_APP_ENABLE_SYNTH)
namespace {

bool read_json_string(const char *json, const char *field, char *out, size_t out_size) {
    if (out == nullptr || out_size == 0) return false;
    out[0] = '\0';
    char key[40] = {};
    snprintf(key, sizeof(key), "\"%s\"", field);
    const char *value = strstr(json, key);
    if (value == nullptr || (value = strchr(value + strlen(key), ':')) == nullptr) return false;
    while (*++value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') {
    }
    if (*value++ != '\"') return false;

    size_t length = 0;
    while (*value != '\0' && *value != '\"' && length + 1 < out_size) {
        char c = *value++;
        if (c == '\\' && *value != '\0') {
            c = *value++;
            if (c == 'n' || c == 'r' || c == 't') c = ' ';
        }
        out[length++] = c;
    }
    out[length] = '\0';
    return *value == '\"';
}

void read_preset_metadata(const char *path, UiPresetEntry *entry) {
    static char json[4096];
    size_t length = 0;
    // A parked save is newer than the file (PresetWriteCache.hpp).
    if (char *pending = presetcache::copyPending(path, length)) {
        length = std::min(length, sizeof(json) - 1);
        memcpy(json, pending, length);
        heap_caps_free(pending);
    } else {
        FILE *file = fopen(path, "rb");
        if (file == nullptr) return;
        length = fread(json, 1, sizeof(json) - 1, file);
        fclose(file);
    }
    json[length] = '\0';

    read_json_string(json, "description", entry->description, sizeof(entry->description));
    read_json_string(json, "author", entry->author, sizeof(entry->author));
}

// Parses a single top-level array field straight out of the preset text, so the whole
// (up to 256 KB) preset never has to become a cJSON tree just to list its tabs.
cJSON *parse_json_array(const char *json, const char *field) {
    char key[24] = {};
    snprintf(key, sizeof(key), "\"%s\"", field);
    const char *value = strstr(json, key);
    if (value == nullptr) return nullptr;
    value += strlen(key);
    while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n' || *value == ':') ++value;
    return *value == '[' ? cJSON_ParseWithOpts(value, nullptr, false) : nullptr;
}

char *read_text_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = nullptr;
    if (size > 0 && static_cast<size_t>(size) <= synth::kMaxPresetBytes)
        text = static_cast<char *>(heap_caps_malloc(static_cast<size_t>(size) + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (text != nullptr) text[fread(text, 1, static_cast<size_t>(size), file)] = '\0';
    fclose(file);
    return text;
}

// Returns the end of the JSON object/array starting at `p` (one past its closing bracket).
const char *skip_json_container(const char *p, const char *end) {
    int depth = 0;
    bool in_string = false;
    for (; p < end; ++p) {
        if (in_string) {
            if (*p == '\\') ++p;
            else if (*p == '"') in_string = false;
        } else if (*p == '"') {
            in_string = true;
        } else if (*p == '{' || *p == '[') {
            ++depth;
        } else if ((*p == '}' || *p == ']') && --depth == 0) {
            return p + 1;
        }
    }
    return nullptr;
}

// Finds `"key":` inside [begin, end) and returns the start of its value.
const char *find_json_value(const char *begin, const char *end, const char *key) {
    char quoted[24] = {};
    const int length = snprintf(quoted, sizeof(quoted), "\"%s\"", key);
    for (const char *p = std::search(begin, end, quoted, quoted + length); p != end;
         p = std::search(p + 1, end, quoted, quoted + length)) {
        const char *value = p + length;
        while (value < end && (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n')) ++value;
        if (value >= end || *value != ':') continue;
        ++value;
        while (value < end && (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n')) ++value;
        return value;
    }
    return nullptr;
}

double json_number(const cJSON *object, const char *key, double fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}

// UiControlKind of a widget type, -1 for widgets the display does not show.
int control_kind(const char *type) {
    if (strcmp(type, "knob") == 0) return UI_CONTROL_KNOB;
    if (strcmp(type, "button") == 0) return UI_CONTROL_BUTTON;
    if (strcmp(type, "up-down-button") == 0) return UI_CONTROL_UPDOWN;
    if (strcmp(type, "vu-meter") == 0 || strcmp(type, "vu-meter-horizontal") == 0) return UI_CONTROL_VU;
    return -1;
}

// UiControlKind of the widgets that only a page layout shows, -1 for all others.
int view_kind(const char *type) {
    if (strcmp(type, "drum-sequencer") == 0) return UI_CONTROL_GRID;
    if (strcmp(type, "step-arpeggiator") == 0) return UI_CONTROL_STEPS;
    if (strcmp(type, "adsr") == 0 || strcmp(type, "dx-envelope") == 0) return UI_CONTROL_ENVELOPE;
    return -1;
}

// A value changed on the device since the last full save is only in the parameter journal, not in
// the preset text. Leaves a and b (see paramjournal::Kind) alone when there is none.
void journal_value(const char *widget_id, paramjournal::Kind kind, int index, double &a, double &b) {
    paramjournal::forEach([&](const paramjournal::Entry &e) {
        if (e.kind != kind || e.index != index || strcmp(e.widgetId, widget_id) != 0) return;
        a = static_cast<double>(e.a);
        b = static_cast<double>(e.b);
    });
}

void add_widget_controls(const cJSON *widget, UiPageControls *out) {
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(widget, "type"));
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(widget, "id"));
    if (type == nullptr || id == nullptr) return;
    const int kind = control_kind(type);
    if (kind < 0) return;
    const bool is_button = kind == UI_CONTROL_BUTTON;

    const char *label = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(widget, "label"));
    const cJSON *ui = cJSON_GetObjectItemCaseSensitive(widget, "ui");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(widget, "params");
    if (kind == UI_CONTROL_UPDOWN || kind == UI_CONTROL_VU) {
        if (out->count >= UI_PAGE_CONTROL_CAPACITY) return;
        UiPageControl &control = out->controls[out->count++];
        control = {};
        control.kind = static_cast<uint8_t>(kind);
        snprintf(control.widget_id, sizeof(control.widget_id), "%s", id);
        const char *name = label != nullptr ? label : id;
        snprintf(control.widget_label, sizeof(control.widget_label), "%s", name);
        snprintf(control.name, sizeof(control.name), "%s", name);
        control.ui_x = static_cast<int32_t>(json_number(ui, "x", 0));
        control.ui_y = static_cast<int32_t>(json_number(ui, "y", 0));
        if (kind == UI_CONTROL_VU) {
            control.max = static_cast<float>(std::max(json_number(params, "rangeVolts", 5), 0.1));
            return;
        }
        control.min = static_cast<float>(json_number(params, "min", 0));
        control.max = static_cast<float>(json_number(params, "max", 10));
        control.step = static_cast<float>(json_number(params, "step", 1));
        const cJSON *list = cJSON_GetObjectItemCaseSensitive(params, "valueList");
        const int list_count = std::min(cJSON_GetArraySize(list), static_cast<int>(synth::kValueListMax));
        double list_entry = json_number(params, "listIndex", 0), current = json_number(params, "currentValue", 0);
        journal_value(id, paramjournal::Kind::UpDown, 0, list_entry, current);
        const int list_index = static_cast<int>(list_entry);
        control.list_count = static_cast<uint8_t>(list_count);
        control.list_index = static_cast<uint8_t>(list_index >= 0 && list_index < list_count ? list_index : 0);
        // Same as UpDownButtonState::currentOutput().
        control.value = list_count >= 2 ? static_cast<float>(cJSON_GetArrayItem(list, control.list_index)->valuedouble)
                                        : static_cast<float>(current);
        return;
    }
    const size_t max_count = is_button ? synth::kButtonControlMax : synth::kKnobControlMax;
    const int count = static_cast<int>(json_number(params, is_button ? "buttonCount" : "knobCount", 1));
    const int layer_count = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(params, "layers"));
    int layer = static_cast<int>(json_number(params, "activeLayer", 0));
    if (layer < 0 || layer >= layer_count) layer = 0;
    const cJSON *layer_entry = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(params, "layers"), layer);
    const cJSON *labels = cJSON_GetObjectItemCaseSensitive(layer_entry, "labels");
    const cJSON *entries = cJSON_GetObjectItemCaseSensitive(layer_entry, is_button ? "buttons" : "knobs");
    const cJSON *bindings = cJSON_GetObjectItemCaseSensitive(params, "bindings");

    for (int i = 0; i < count && static_cast<size_t>(i) < max_count && out->count < UI_PAGE_CONTROL_CAPACITY; ++i) {
        const cJSON *entry = cJSON_GetArrayItem(entries, i);
        UiPageControl &control = out->controls[out->count++];
        control = {};
        snprintf(control.widget_id, sizeof(control.widget_id), "%s", id);
        const char *widget_label = label != nullptr ? label : id;
        snprintf(control.widget_label, sizeof(control.widget_label), "%s", widget_label);
        const char *control_label = cJSON_GetStringValue(cJSON_GetArrayItem(labels, i));
        if (control_label != nullptr && control_label[0] != '\0')
            snprintf(control.name, sizeof(control.name), "%s", control_label);
        else if (count == 1)
            snprintf(control.name, sizeof(control.name), "%s", widget_label);
        else
            snprintf(control.name, sizeof(control.name), "%s %d", widget_label, i + 1);
        control.control_index = static_cast<uint8_t>(layer * max_count + i);
        control.kind = static_cast<uint8_t>(kind);
        control.ui_x = static_cast<int32_t>(json_number(ui, "x", 0));
        control.ui_y = static_cast<int32_t>(json_number(ui, "y", 0));

        const cJSON *list = cJSON_GetObjectItemCaseSensitive(entry, "valueList");
        const int list_count = std::min(cJSON_GetArraySize(list), static_cast<int>(synth::kValueListMax));
        if (is_button) {
            control.switch_mode = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(bindings, i), "switchMode"));
            double list_entry = json_number(entry, "listIndex", 0);
            double was_above = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(entry, "wasAbove")) ? 1 : 0;
            journal_value(id, paramjournal::Kind::Button, control.control_index, list_entry, was_above);
            control.was_above = was_above != 0;
            control.list_count = static_cast<uint8_t>(list_count);
            const int list_index = static_cast<int>(list_entry);
            control.list_index = static_cast<uint8_t>(list_index >= 0 && list_index < list_count ? list_index : 0);
            // Same as ButtonControl::currentOutput().
            control.value = list_count >= 2
                                ? static_cast<float>(cJSON_GetArrayItem(list, control.list_index)->valuedouble)
                                : static_cast<float>(control.was_above ? json_number(entry, "value127", 10.0)
                                                                       : json_number(entry, "value0", 0.0));
        } else {
            double raw = json_number(entry, "raw", 0), unused = 0;
            journal_value(id, paramjournal::Kind::Knob, control.control_index, raw, unused);
            control.raw = static_cast<uint8_t>(raw < 0 ? 0 : raw > 127 ? 127 : raw + 0.5);
            nodes::knob::KnobControl knob{};
            knob.raw = control.raw;
            knob.point1Out = static_cast<float>(json_number(entry, "point1Out", 0));
            knob.point2Out = static_cast<float>(json_number(entry, "point2Out", 10));
            knob.valueListCount = static_cast<uint8_t>(list_count);
            for (int v = 0; v < list_count; ++v)
                knob.valueList[v] = static_cast<float>(cJSON_GetArrayItem(list, v)->valuedouble);
            control.value = knob.mappedValue();
        }
    }
}

// Parses each widget of one "pages.<section>.widgets" array on its own, so big non-control
// widgets (e.g. wavetables) never become cJSON trees.
void add_section_controls(const char *pages, const char *pages_end, const char *section, const char *page_id,
                          UiPageControls *out, std::vector<UiPageControl> &views) {
    const char *object = find_json_value(pages, pages_end, section);
    const char *object_end = object != nullptr && *object == '{' ? skip_json_container(object, pages_end) : nullptr;
    const char *array = object_end != nullptr ? find_json_value(object, object_end, "widgets") : nullptr;
    if (array == nullptr || *array != '[') return;
    const char *array_end = skip_json_container(array, object_end);
    if (array_end == nullptr) return;

    for (const char *p = array + 1; p < array_end;) {
        if (*p != '{') {
            ++p;
            continue;
        }
        const char *widget_end = skip_json_container(p, array_end);
        if (widget_end == nullptr) return;
        const char *type = find_json_value(p, widget_end, "type");
        if (type != nullptr && (strncmp(type, "\"knob\"", 6) == 0 || strncmp(type, "\"button\"", 8) == 0 ||
                                strncmp(type, "\"up-down-button\"", 16) == 0 || strncmp(type, "\"vu-meter", 9) == 0)) {
            cJSON *widget = cJSON_ParseWithLength(p, static_cast<size_t>(widget_end - p));
            const char *widget_page = cJSON_GetStringValue(
                cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(widget, "ui"), "pageId"));
            // Presets saved before multi-page support have no pageId: the section is the page.
            if (strcmp(widget_page != nullptr ? widget_page : section, page_id) == 0) add_widget_controls(widget, out);
            cJSON_Delete(widget);
        } else if (type != nullptr && views.size() < 255) {
            // Only four short strings: the widget itself can hold eight patterns.
            const auto text = [&](const char *key, char *copy, size_t size) {
                const char *value = find_json_value(p, widget_end, key);
                cJSON *string = value != nullptr && *value == '"' ? cJSON_ParseWithOpts(value, nullptr, false) : nullptr;
                snprintf(copy, size, "%s", cJSON_IsString(string) ? string->valuestring : "");
                cJSON_Delete(string);
                return copy[0] != '\0';
            };
            char type_name[24], widget_page[32];
            UiPageControl view{};
            const int kind = text("type", type_name, sizeof(type_name)) ? view_kind(type_name) : -1;
            if (kind >= 0 && text("id", view.widget_id, sizeof(view.widget_id)) &&
                strcmp(text("pageId", widget_page, sizeof(widget_page)) ? widget_page : section, page_id) == 0) {
                view.kind = static_cast<uint8_t>(kind);
                if (!text("label", view.name, sizeof(view.name))) snprintf(view.name, sizeof(view.name), "%s", view.widget_id);
                views.push_back(view);
            }
        }
        p = widget_end;
    }
}

// Refreshed by the UI storage worker; status polling never touches LittleFS.
std::atomic<uint32_t> s_preset_position{(1u << 16) | 1u};

std::atomic<uint32_t> s_layout_sequence{0};

// The preset text at `path`: a save still parked in PSRAM is newer than the file.
char *read_preset_text(const char *path) {
    size_t size = 0;
    char *pending = presetcache::copyPending(path, size);
    if (pending == nullptr) return read_text_file(path);
    auto *text = static_cast<char *>(heap_caps_realloc(pending, size + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (text == nullptr) heap_caps_free(pending);
    else text[size] = '\0';
    return text;
}

int32_t layout_number(const cJSON *item, const char *key, int32_t fallback, int32_t min, int32_t max) {
    return static_cast<int32_t>(std::clamp<double>(json_number(item, key, fallback), min, max));
}

uint32_t layout_color(const cJSON *item, const char *key) {
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, key));
    unsigned rgb = 0;
    return text != nullptr && strlen(text) == 7 && sscanf(text, "#%6x", &rgb) == 1 ? rgb : UI_LAYOUT_COLOR_DEFAULT;
}

// "keys" or "pads" of a layout.
void read_layout_notes(const cJSON *entry, bool pads, UiLayoutNotes &out) {
    out = {};
    NoteSurface &surface = out.surface;
    surface.kind = pads ? NoteSurface::Pads : NoteSurface::Keys;
    surface.channel = static_cast<uint8_t>(layout_number(entry, "ch", 1, 1, 16) - 1);
    const char *velocity = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "vel"));
    surface.velocityByPosition = velocity == nullptr || strcmp(velocity, "fixed") != 0;
    surface.first = static_cast<uint8_t>(layout_number(entry, "first", pads ? 36 : 48, 0, 127));
    if (!pads) {
        surface.first -= surface.first % 12; // starts with a C
        surface.octaves = static_cast<uint8_t>(layout_number(entry, "oct", 2, 1, 5));
        return;
    }
    surface.rows = static_cast<uint8_t>(layout_number(entry, "rows", 4, 1, 8));
    surface.columns = static_cast<uint8_t>(layout_number(entry, "cols", 4, 1, 8));
    const char *mode = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "mode"));
    if (mode != nullptr && strcmp(mode, "scale") == 0) {
        constexpr int kLast = nodes::quantizer::kScaleCount - 2; // without "Custom"
        surface.fillScale(surface.first, nodes::quantizer::kScaleMasks[layout_number(entry, "scale", 1, 0, kLast)]);
        return;
    }
    const cJSON *notes = cJSON_GetObjectItemCaseSensitive(entry, "notes");
    const cJSON *names = cJSON_GetObjectItemCaseSensitive(entry, "names");
    for (int i = 0; i < surface.rows * surface.columns; ++i) {
        const cJSON *note = cJSON_GetArrayItem(notes, i);
        surface.notes[i] = static_cast<uint8_t>(cJSON_IsNumber(note) ? std::clamp(note->valueint, 0, 127)
                                                                     : std::min(surface.first + i, 127));
        const char *name = cJSON_GetStringValue(cJSON_GetArrayItem(names, i));
        snprintf(out.names[i], sizeof(out.names[i]), "%s", name != nullptr ? name : drumName(surface.notes[i]));
    }
}

void add_layout_item(const cJSON *entry, UiPageControls *out, const std::vector<UiPageControl> &views) {
    const auto text_of = [entry](const char *key) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, key));
        return text != nullptr ? text : "";
    };
    if (out->item_count >= UI_LAYOUT_ITEM_CAPACITY) return;
    UiLayoutItem item{};
    const char *type = text_of("t");
    const int kind = strcmp(type, "updown") == 0  ? UI_CONTROL_UPDOWN
                     : strcmp(type, "vu") == 0    ? UI_CONTROL_VU
                     : strcmp(type, "grid") == 0  ? UI_CONTROL_GRID
                     : strcmp(type, "steps") == 0 ? UI_CONTROL_STEPS
                     : strcmp(type, "env") == 0   ? UI_CONTROL_ENVELOPE
                                                  : control_kind(type);
    if (kind >= UI_CONTROL_GRID) {
        // Added on demand, so that they take no place from the page's knobs and buttons.
        for (const UiPageControl &view : views)
            if (view.kind == kind && strcmp(view.widget_id, text_of("id")) == 0 &&
                out->count < std::size(out->controls)) {
                out->controls[out->count++] = view;
                break;
            }
    }
    if (kind >= 0) {
        const int index = layout_number(entry, "i", 0, 0, 255);
        const int per_layer = kind == UI_CONTROL_BUTTON ? synth::kButtonControlMax : synth::kKnobControlMax;
        uint16_t found = 0;
        while (found < out->count && (out->controls[found].kind != kind ||
                                      out->controls[found].control_index % per_layer != index ||
                                      strcmp(out->controls[found].widget_id, text_of("id")) != 0))
            ++found;
        if (found == out->count) return; // the widget was deleted after the layout was drawn
        item.kind = UI_LAYOUT_CONTROL;
        item.control = static_cast<uint8_t>(found);
        item.name_pos = strcmp(text_of("name"), "top") == 0    ? UI_NAME_TOP
                        : strcmp(text_of("name"), "none") == 0 ? UI_NAME_NONE
                                                               : UI_NAME_BOTTOM;
        item.fader = kind == UI_CONTROL_KNOB && strcmp(text_of("look"), "fader") == 0;
        item.show_value = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(entry, "showValue"));
        item.background = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(entry, "background"));
        item.playhead = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(entry, "playhead"));
    } else if (strcmp(type, "label") == 0) {
        item.kind = UI_LAYOUT_LABEL;
        item.align = strcmp(text_of("align"), "center") == 0 ? 1 : strcmp(text_of("align"), "right") == 0 ? 2 : 0;
    } else if (strcmp(type, "nav") == 0) {
        item.kind = UI_LAYOUT_NAV;
        snprintf(item.target, sizeof(item.target), "%s", text_of("target"));
    } else if (strcmp(type, "box") == 0) {
        item.kind = UI_LAYOUT_BOX;
        item.background = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(entry, "fill"));
        item.border = static_cast<uint8_t>(layout_number(entry, "border", 1, 0, 8));
        item.radius = static_cast<uint8_t>(layout_number(entry, "radius", 4, 0, 32));
    } else if (strcmp(type, "keys") == 0 || strcmp(type, "pads") == 0) {
        if (out->notes_count >= UI_LAYOUT_NOTES_CAPACITY) return;
        item.kind = UI_LAYOUT_NOTES;
        item.control = out->notes_count;
        read_layout_notes(entry, strcmp(type, "pads") == 0, out->notes[out->notes_count++]);
    } else {
        return;
    }
    // Negative: the element hangs over the left or top edge of the page.
    item.x = static_cast<int16_t>(layout_number(entry, "x", 0, -4096, 4096));
    item.y = static_cast<int16_t>(layout_number(entry, "y", 0, -4096, 4096));
    item.w = static_cast<int16_t>(layout_number(entry, "w", 155, 16, 4096));
    item.h = static_cast<int16_t>(layout_number(entry, "h", 95, 16, 4096));
    item.font = static_cast<uint8_t>(layout_number(entry, "font", 16, 0, 255));
    item.value_font = static_cast<uint8_t>(layout_number(entry, "valueFont", 24, 0, 255));
    item.color = layout_color(entry, "color");
    item.text_color = layout_color(entry, item.kind == UI_LAYOUT_BOX ? "borderColor" : "textColor");
    snprintf(item.text, sizeof(item.text), "%s", text_of("text"));
    out->items[out->item_count++] = item;
}

// Takes the layout of `page_id` from "lcdLayouts". One drawn for a larger page area than this
// display has is ignored, the page then keeps its automatic rows.
void read_page_layout(const char *json, const char *end, const char *page_id, UiPageControls *out,
                      const std::vector<UiPageControl> &views) {
    UiDisplayInfo display{};
    const char *array = find_json_value(json, end, "lcdLayouts");
    const char *array_end = array != nullptr && *array == '[' ? skip_json_container(array, end) : nullptr;
    if (array_end == nullptr || !ui_display_info(&display)) return;
    for (const char *p = array + 1; p < array_end;) {
        if (*p != '{') {
            ++p;
            continue;
        }
        const char *entry_end = skip_json_container(p, array_end);
        if (entry_end == nullptr) return;
        cJSON *layout = cJSON_ParseWithLength(p, static_cast<size_t>(entry_end - p));
        const char *page = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(layout, "page"));
        const cJSON *items = cJSON_GetObjectItemCaseSensitive(layout, "items");
        const bool match = page != nullptr && strcmp(page, page_id) == 0;
        if (match && cJSON_IsArray(items) && json_number(layout, "w", 0) <= display.content_width &&
            json_number(layout, "h", 0) <= display.content_height) {
            out->has_layout = true;
            const cJSON *item;
            cJSON_ArrayForEach(item, items) add_layout_item(item, out, views);
        }
        cJSON_Delete(layout);
        if (match) return;
        p = entry_end;
    }
}

// Only the display storage worker reads this snapshot. Tabs and all pages share
// one PSRAM copy instead of reopening the same preset for every page.
const char *display_preset_text() {
    static char *json = nullptr;
    static uint32_t sequence = UINT32_MAX;
    static uint32_t layout_sequence = 0;
    const uint32_t current = Feature::Synth::engine().presetChangeSequence();
    const uint32_t current_layout = s_layout_sequence.load(std::memory_order_acquire);
    if (sequence != current || layout_sequence != current_layout || json == nullptr) {
        heap_caps_free(json);
        char path[300] = {}, name[presetpaths::kMaxNameLen] = {};
        presetpaths::resolveActivePath(path, sizeof(path), name, sizeof(name));
        json = read_preset_text(path);
        sequence = current;
        layout_sequence = current_layout;
    }
    return json;
}

} // namespace
#endif

extern "C" void ui_layout_changed(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    s_layout_sequence.fetch_add(1, std::memory_order_release);
#endif
}

extern "C" uint32_t ui_layout_sequence(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return s_layout_sequence.load(std::memory_order_acquire);
#else
    return 0;
#endif
}

#if !defined(CONFIG_APP_ENABLE_LVGL)
extern "C" bool ui_display_info(UiDisplayInfo *) { return false; } // else in touch_ui.cpp
#endif

extern "C" bool ui_read_knob_activity(KnobActivity *activity) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return activity != nullptr && Feature::Synth::engine().readKnobActivity(*activity);
#else
    return false;
#endif
}

extern "C" bool oled_read_knob_activity(KnobActivity *activity) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return activity != nullptr && Feature::Synth::engine().readKnobActivity(*activity, 1);
#else
    return false;
#endif
}

extern "C" bool ui_synth_status(UiSynthStatus *status) {
    if (status == nullptr) return false;
    *status = {};
#if defined(CONFIG_APP_ENABLE_SYNTH)
    status->audio_core_load = Feature::Synth::engine().audioCoreLoadPercent();
    // Same effective tempo the Clock/Sequencer nodes run at (and the browser's BPM badge shows).
    status->master_clock_bpm = synth::masterTempo();
    status->transport_running = synth::transport().running();
    status->clock_missing = synth::transport().external() && !synth::transport().clockPresent();
    status->master_volume = synth::deviceSettings().volume;
    const auto now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    status->tempo_direction = static_cast<int8_t>(synth::masterClock().takeover.direction(now_ms));
    status->volume_direction = static_cast<int8_t>(synth::deviceSettings().volumeTakeover.direction(now_ms));
    const SynthEngine::MidiVoiceUsageSnapshot voices = Feature::Synth::engine().midiVoiceUsage();
    status->active_voices = voices.active;
    status->maximum_voices = voices.maximum;
    status->underruns = Feature::Synth::dma_underrun_count();
    status->preset_change_sequence = Feature::Synth::engine().presetChangeSequence();
    Feature::Synth::engine().readCurrentPresetName(status->preset_name, sizeof(status->preset_name));
    const uint32_t position = s_preset_position.load(std::memory_order_relaxed);
    status->preset_number = position & 0xffffu;
    status->preset_count = position >> 16;
#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
    if (Feature::MIDI::is_connected()) snprintf(status->midi_name, sizeof(status->midi_name), "USB MIDI");
#endif
#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
    if (Feature::BLE::MIDI::connected_count() > 0)
        snprintf(status->midi_name, sizeof(status->midi_name), "BLE MIDI");
#endif
    return true;
#else
    return false;
#endif
}

extern "C" void ui_network_address(char *out, size_t out_size) {
    if (out == nullptr || out_size == 0) return;
    out[0] = '\0';
#if defined(CONFIG_APP_ENABLE_ETHERNET) || defined(CONFIG_APP_ENABLE_WIFI)
    Feature::Net::address(out, out_size);
#endif
}

extern "C" int ui_preset_program(const char *name) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return programs::numberOf(name);
#else
    return 0;
#endif
}

extern "C" bool ui_program_owner(int number, char *out, size_t out_size) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return programs::name(number, out, out_size);
#else
    return false;
#endif
}

extern "C" void ui_preset_program_set(const char *name, int number) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    programs::assign(name, number);
#endif
}

extern "C" uint32_t ui_preset_programs_sequence(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return programs::sequence();
#else
    return 0;
#endif
}

extern "C" bool ui_crash_report(UiCrash *out) {
    const Feature::Crash::Report *report = Feature::Crash::report();
    if (report == nullptr || out == nullptr) return report != nullptr;
    out->fresh = Feature::Crash::fresh();
    snprintf(out->title, sizeof(out->title), "%.47s", report->title);
    snprintf(out->detail, sizeof(out->detail), "%.127s", report->detail);
    int length = snprintf(out->facts, sizeof(out->facts), "Firmware: %.47s", report->version);
    if (report->processor)
        snprintf(out->facts + length, sizeof(out->facts) - length, "\nTask: %.15s\nProgram counter: 0x%08lx", report->task,
                 static_cast<unsigned long>(report->pc));
    return true;
}

extern "C" void ui_network_ip(char *out, size_t out_size) {
    if (out == nullptr || out_size == 0) return;
    snprintf(out, out_size, "--");

#if defined(CONFIG_APP_ENABLE_ETHERNET) || defined(CONFIG_APP_ENABLE_WIFI)
    esp_netif_ip_info_t info{};
#endif
#if defined(CONFIG_APP_ENABLE_ETHERNET)
    if (Feature::Ethernet::get_ip_info(info) == ESP_OK && info.ip.addr != 0)
        ip4addr_ntoa_r(reinterpret_cast<const ip4_addr_t *>(&info.ip), out, out_size);
#endif
#if defined(CONFIG_APP_ENABLE_WIFI)
    if (strcmp(out, "--") == 0 && Feature::WiFi::get_ip_info(info) == ESP_OK && info.ip.addr != 0)
        ip4addr_ntoa_r(reinterpret_cast<const ip4_addr_t *>(&info.ip), out, out_size);
#endif
}

extern "C" bool ui_autosave_get(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return synth::deviceSettings().paramAutosave;
#else
    return false;
#endif
}

extern "C" bool ui_panic_visible(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return synth::deviceSettings().showPanic;
#else
    return false;
#endif
}

extern "C" void ui_panic_visible_set(bool on) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    synth::deviceSettings().showPanic = on;
    Feature::Synth::request_device_settings_save(); // written in the next output pause
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    Feature::Synth::broadcast_json(on ? "{\"type\":\"deviceSettings\",\"showPanic\":true}"
                                      : "{\"type\":\"deviceSettings\",\"showPanic\":false}");
#endif
#else
    (void)on;
#endif
}

extern "C" bool ui_hotspot(char *ssid, size_t ssid_size, char *password, size_t password_size) {
#if defined(CONFIG_APP_ENABLE_WIFI_CAPTIVE_PORTAL)
    if (!Feature::WiFi::is_captive_portal_active()) return false;
    return ssid == nullptr || Feature::WiFi::hotspot_credentials(ssid, ssid_size, password, password_size);
#else
    (void)ssid, (void)ssid_size, (void)password, (void)password_size;
    return false;
#endif
}

extern "C" bool ui_device_password_set(void) {
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    return Feature::Web::Guard::password_set();
#else
    return false;
#endif
}

extern "C" void ui_device_password_clear(void) {
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    Feature::Web::Guard::clear_password();
#endif
}

#if defined(CONFIG_APP_ENABLE_LVGL)
extern "C" int ui_brightness(void) {
    return Feature::LVGL::brightness_available() ? Feature::LVGL::brightness() : -1;
}

extern "C" void ui_brightness_set(int percent, bool final) { Feature::LVGL::set_brightness(percent, final); }

extern "C" int ui_dim_after(void) { return Feature::LVGL::dim_after(); }

extern "C" void ui_dim_after_set(int minutes) { Feature::LVGL::set_dim_after(minutes); }
#endif

extern "C" bool ui_battery_read(UiBattery *out) {
#if defined(CONFIG_CROWPANEL_BATTERY_STATUS)
    Board::BatteryStatus status{};
    // Without a battery the charger reports a voltage no cell has.
    if (Board::read_battery(status) != ESP_OK || status.millivolts < 2500) return false;
    *out = {status.percent, status.state == 1 || status.state == 2};
    return true;
#else
    (void)out;
    return false;
#endif
}

extern "C" void ui_record_state(UiRecord *out) {
    *out = {};
#if defined(CONFIG_APP_ENABLE_SYNTH)
    const Feature::Recorder::State state = Feature::Recorder::state();
    *out = {Feature::Recorder::available(), state.recording, state.seconds};
#endif
}

extern "C" bool ui_record_toggle(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    if (!Feature::Recorder::state().recording) return Feature::Recorder::start() == ESP_OK;
    Feature::Recorder::stop();
    return true;
#else
    return false;
#endif
}

extern "C" void ui_autosave_set(bool on) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    synth::deviceSettings().paramAutosave = on;
    Feature::Synth::request_device_settings_save(); // written in the next output pause
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    // Open browsers follow the switch (main.js "deviceSettings").
    Feature::Synth::broadcast_json(on ? "{\"type\":\"deviceSettings\",\"paramAutosave\":true}"
                                      : "{\"type\":\"deviceSettings\",\"paramAutosave\":false}");
#endif
#else
    (void)on;
#endif
}

extern "C" bool ui_save_parameters(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::engine().rememberSavedControls();
    return paramjournal::saveNow();
#else
    return false;
#endif
}

#if defined(CONFIG_APP_ENABLE_SYNTH)
static_assert(UI_MIDI_PREV == static_cast<int>(Feature::Synth::kMidiPrevPreset) &&
              UI_MIDI_NEXT == static_cast<int>(Feature::Synth::kMidiNextPreset) &&
              UI_MIDI_TEMPO == static_cast<int>(Feature::Synth::kMidiTempo) &&
              UI_MIDI_VOLUME == static_cast<int>(Feature::Synth::kMidiVolume));

// Open browsers follow (main.js "deviceSettings"); the tempo binding is in the periodic "masterClock" message.
static void broadcast_global_midi() {
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    const auto &ds = synth::deviceSettings();
    char json[192];
    snprintf(json, sizeof(json),
             "{\"type\":\"deviceSettings\",\"prevCc\":%d,\"prevChannel\":%d,\"nextCc\":%d,\"nextChannel\":%d,"
             "\"volume\":%.3f,\"volumeCc\":%d,\"volumeChannel\":%d}",
             ds.prevCc, ds.prevChannel, ds.nextCc, ds.nextChannel, static_cast<double>(ds.volume), ds.volumeCc,
             ds.volumeChannel);
    Feature::Synth::broadcast_json(json);
#endif
}
#endif

extern "C" bool ui_global_midi_state(UiGlobalMidi *out) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    if (Feature::Synth::s_globalMidiLearned.exchange(false)) broadcast_global_midi();
    const auto &ds = synth::deviceSettings();
    const auto &mc = synth::masterClock();
    const int bindings[UI_MIDI_TARGETS][2] = {{ds.prevCc, ds.prevChannel}, {ds.nextCc, ds.nextChannel},
                                              {mc.midiCc, mc.midiChannel}, {ds.volumeCc, ds.volumeChannel}};
    for (int i = 0; i < UI_MIDI_TARGETS; ++i) {
        out->cc[i] = static_cast<int16_t>(bindings[i][0]);
        out->channel[i] = static_cast<int16_t>(bindings[i][1]);
        out->panel[i] = static_cast<uint8_t>(Feature::Panel::global_element(i));
    }
    out->learning = Feature::Synth::s_globalMidiLearn.load();
    out->volume = ds.volume;
    return true;
#else
    (void)out;
    return false;
#endif
}

extern "C" void ui_global_midi_learn(int target) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::s_globalMidiLearn.store(target);
#else
    (void)target;
#endif
}

extern "C" void ui_global_midi_clear(int target) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::s_globalMidiLearn.store(-1);
    Feature::Synth::bind_global_midi(target, -1, -1);
    broadcast_global_midi();
    if (Feature::Panel::global_element(target) != 0) {
        Feature::Panel::clear_global(target);
        if (Feature::Panel::detail::s_settings_changed != nullptr) Feature::Panel::detail::s_settings_changed();
    }
#else
    (void)target;
#endif
}

extern "C" bool ui_panel_elements(UiPanelElement *out) {
    for (int i = 0; i < panel::kElements; ++i) out[i] = {};
#if defined(CONFIG_APP_ENABLE_SYNTH)
    using namespace Feature::Panel;
    constexpr const char *kTurns[] = {nullptr, "No function", "Master Tempo", "Master Volume", "Preset", "Page"};
    constexpr const char *kPresses[] = {nullptr, "No function", "Previous Preset", "Next Preset", "Previous Page",
                                        "Next Page", "Play/Stop", "Panic"};
    const uint16_t turns = Feature::Synth::engine().panelTurnBound(), presses = Feature::Synth::engine().panelPressBound();
    for (int i = 0; i < panel::kElements; ++i) {
        const Element &e = settings().elements[i];
        if (e.kind == Kind::None) continue;
        out[i].exists = true;
        out[i].turns = e.turns();
        out[i].presses = e.presses();
        out[i].pot = e.pot();
        out[i].turn_learned = turns >> i & 1;
        out[i].press_learned = presses >> i & 1;
        out[i].automatic = settings().automatic;
        snprintf(out[i].name, sizeof(out[i].name), "%s", e.name);
        if (e.turns()) out[i].turn_function = kTurns[static_cast<int>(e.turn)];
        if (e.presses()) out[i].press_function = kPresses[static_cast<int>(e.press)];
    }
    return any();
#else
    return false;
#endif
}

extern "C" bool ui_panel_page(const panel::Page *page) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return Feature::Synth::engine().setPanelPage(*page);
#else
    (void)page;
    return true;
#endif
}

extern "C" bool ui_panel_assignment(panel::Assignment *out, uint32_t *sequence) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return Feature::Synth::engine().readPanelAssignment(*out, *sequence);
#else
    (void)out;
    (void)sequence;
    return false;
#endif
}

#if defined(CONFIG_APP_ENABLE_SYNTH)
// To the engine and, with another type, to the open browsers.
static void send_panel_change(const char *type, const char *browser_type, const char *body) {
    char json[192];
    snprintf(json, sizeof(json), "{\"type\":\"%s\",%s}", type, body);
    if (!liveparam::post(Feature::Synth::live_param_queue(), cJSON_Parse(json))) return;
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    snprintf(json, sizeof(json), "{\"type\":\"%s\",%s}", browser_type, body);
    Feature::Synth::broadcast_json(json);
#else
    (void)browser_type;
#endif
}
#endif

extern "C" void ui_panel_learn(const char *widget_id, uint8_t index, int element) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    char body[128];
    snprintf(body, sizeof(body), "\"widgetId\":\"%s\",\"params\":{\"panelIndex\":%d,\"panel\":%d}", widget_id, index + 1, element);
    send_panel_change("paramUpdate", "deviceParamUpdate", body);
#else
    (void)widget_id;
    (void)index;
    (void)element;
#endif
}

extern "C" void ui_panel_clear(int element) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    char body[16];
    snprintf(body, sizeof(body), "\"n\":%d", element);
    send_panel_change("panelClear", "panelClear", body);
#else
    (void)element;
#endif
}

extern "C" void ui_master_volume_set(float volume, bool final) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    synth::deviceSettings().volume = synth::clampDeviceVolume(volume);
    if (!final) return;
    Feature::Synth::request_device_settings_save(); // written in the next output pause
    broadcast_global_midi();
#else
    (void)volume;
    (void)final;
#endif
}

extern "C" bool ui_ble_available(void) {
#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    return true;
#else
    return false;
#endif
}

extern "C" void ui_ble_state(UiBleState *out) {
    memset(out, 0, sizeof(*out));
#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    namespace BLE = Feature::BLE;
    out->ready = BLE::is_ready();
    out->scanning = BLE::is_scanning();
    out->connecting = BLE::is_connecting();
    // The entry of an address, added if it is not listed yet.
    const auto entry = [out](const ble_addr_t &addr, const char *name, const char *device_class) -> UiBleDevice * {
        char mac[sizeof(UiBleDevice::mac)];
        BLE::format_mac(addr, mac, sizeof(mac));
        UiBleDevice *device = std::find_if(out->devices, out->devices + out->count,
                                           [&mac](const UiBleDevice &d) { return strcmp(d.mac, mac) == 0; });
        if (device == out->devices + UI_BLE_CAPACITY) return nullptr;
        if (device == out->devices + out->count) {
            ++out->count;
            snprintf(device->mac, sizeof(device->mac), "%s", mac);
        }
        if (device->name[0] == '\0') snprintf(device->name, sizeof(device->name), "%s", name);
        if (device->device_class[0] == '\0') snprintf(device->device_class, sizeof(device->device_class), "%s", device_class);
        return device;
    };
    for (int i = 0; i < BLE::known_device_count(); ++i) {
        const BLE::KnownDevice known = BLE::known_device_at(i);
        if (UiBleDevice *device = entry(known.addr, known.name, "")) {
            device->known = true;
            device->autoconnect = known.autoconnect;
        }
    }
    for (int i = 0; i < BLE::connected_device_count(); ++i) {
        const BLE::ConnectedDevice connected = BLE::connected_device_at(i);
        if (UiBleDevice *device = entry(connected.addr, connected.name, connected.device_class)) device->connected = true;
    }
    // MIDI first, then other devices with a name. The rest are phones, tags and the like.
    for (const bool midi : {true, false})
        for (int i = 0; i < BLE::discovered_device_count(); ++i) {
            const BLE::DiscoveredDevice found = BLE::discovered_device_at(i);
            if ((strcmp(found.device_class, "MIDI") == 0) != midi) continue;
            if (midi || found.name[0] != '\0' || found.device_class[0] != '\0') entry(found.addr, found.name, found.device_class);
        }
#endif
}

extern "C" bool ui_ble_action(UiBleAction action, const char *mac) {
#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    namespace BLE = Feature::BLE;
    if (!BLE::is_ready()) return false;
    switch (action) {
    case UI_BLE_SCAN: return BLE::start_scan(5000) == ESP_OK;
    case UI_BLE_CONNECT: return BLE::connect_by_mac(mac) == ESP_OK;
    case UI_BLE_DISCONNECT: return BLE::disconnect_by_mac(mac) == ESP_OK;
    case UI_BLE_FORGET: return BLE::forget(mac) == ESP_OK;
    case UI_BLE_AUTO_ON:
    case UI_BLE_AUTO_OFF: return BLE::set_autoconnect(mac, action == UI_BLE_AUTO_ON) == ESP_OK;
    }
#else
    (void)action;
    (void)mac;
#endif
    return false;
}

extern "C" bool ui_wifi_available(void) {
#if defined(CONFIG_APP_ENABLE_WIFI)
    return true;
#else
    return false;
#endif
}

extern "C" void ui_wifi_configured_ssid(char *out, size_t out_size) {
    if (out == nullptr || out_size == 0) return;
    out[0] = '\0';
#if defined(CONFIG_APP_ENABLE_WIFI)
    snprintf(out, out_size, "%s", Feature::WiFi::configured_ssid());
#endif
}

extern "C" void ui_wifi_status(char *out, size_t out_size) {
    if (out == nullptr || out_size == 0) return;
    out[0] = '\0';
#if defined(CONFIG_APP_ENABLE_WIFI)
    wifi_ap_record_t ap{};
    if (Feature::WiFi::is_connected() && Feature::WiFi::get_ap_info(ap) == ESP_OK) {
        snprintf(out, out_size, "WiFi: %s (%d dBm)", reinterpret_cast<const char *>(ap.ssid), ap.rssi);
    } else if (Feature::WiFi::is_captive_portal_active()) {
        snprintf(out, out_size, "WiFi: setup hotspot active");
    } else {
        snprintf(out, out_size, "WiFi: not connected");
    }
#endif
}

extern "C" bool ui_wifi_apply(const char *ssid, const char *password) {
#if defined(CONFIG_APP_ENABLE_WIFI)
    if (ssid == nullptr) return false;
    // The password field is never pre-filled: left empty for the network that is already
    // configured it means "keep the stored password". Copied first - apply_settings() writes
    // the very buffer configured_password() points at.
    const bool keep = (password == nullptr || password[0] == '\0') && ssid[0] != '\0' &&
                      strcmp(ssid, Feature::WiFi::configured_ssid()) == 0;
    char password_copy[65] = {};
    snprintf(password_copy, sizeof(password_copy), "%s",
             keep ? Feature::WiFi::configured_password() : (password != nullptr ? password : ""));
    char ssid_copy[33] = {};
    snprintf(ssid_copy, sizeof(ssid_copy), "%s", ssid);
    return Feature::WiFi::apply_settings(ssid_copy, password_copy) == ESP_OK;
#else
    (void)ssid;
    (void)password;
    return false;
#endif
}

extern "C" bool ui_wifi_scan_start(void) {
#if defined(CONFIG_APP_ENABLE_WIFI)
    return Feature::WiFi::scan_start();
#else
    return false;
#endif
}

extern "C" int ui_wifi_scan_poll(UiWifiScan *out) {
#if defined(CONFIG_APP_ENABLE_WIFI)
    switch (Feature::WiFi::scan_state()) {
    case Feature::WiFi::ScanState::Running:
        return 0;
    case Feature::WiFi::ScanState::Done: {
        if (out == nullptr) return -1;
        const int count = Feature::WiFi::async_scan_count < UI_WIFI_SCAN_CAPACITY ? Feature::WiFi::async_scan_count
                                                                                 : UI_WIFI_SCAN_CAPACITY;
        out->count = static_cast<uint16_t>(count);
        for (int i = 0; i < count; ++i) {
            const auto &found = Feature::WiFi::async_scan_results[i];
            static_assert(sizeof(out->networks[i].ssid) == sizeof(found.ssid), "SSID buffers must match");
            memcpy(out->networks[i].ssid, found.ssid, sizeof(found.ssid));
            out->networks[i].ssid[sizeof(found.ssid) - 1] = '\0';
            out->networks[i].rssi = found.rssi;
            out->networks[i].secured = found.authmode != WIFI_AUTH_OPEN;
        }
        return 1;
    }
    default:
        return -1;
    }
#else
    (void)out;
    return -1;
#endif
}

extern "C" bool ui_list_presets(UiPresetList *list) {
    if (list == nullptr) return false;
    memset(list, 0, sizeof(*list));
#if defined(CONFIG_APP_ENABLE_SYNTH)
    const uint32_t content = presetnames::gContentSequence.load();
    const presetnames::List names;
    char active_path[300] = {};
    char active_name[presetpaths::kMaxNameLen] = {};
    presetpaths::resolveActivePath(active_path, sizeof(active_path), active_name, sizeof(active_name));
    s_preset_position.store((static_cast<uint32_t>(names.count() + 1) << 16) |
                                static_cast<uint32_t>(names.indexOf(active_name) + 2),
                            std::memory_order_relaxed);

    // Description and author are in the preset files. Opening all of them takes seconds, so only
    // those that have changed. Called by the display's storage task alone.
    static UiPresetList *cache = nullptr;
    static uint32_t cached_content = 0;
    if (cache != nullptr && cached_content == content) {
        memcpy(list, cache, sizeof(*list));
        return true;
    }
    const presetnames::Changes changes = presetnames::takeChanges();
    const auto read = [&](const char *path, UiPresetEntry *preset) {
        if (cache != nullptr && !changes.contains(path)) {
            for (size_t i = 0; i < cache->count; ++i) {
                if (strcmp(cache->entries[i].file_name, preset->file_name) != 0) continue;
                *preset = cache->entries[i];
                return;
            }
        }
        read_preset_metadata(path, preset);
        vTaskDelay(pdMS_TO_TICKS(10)); // after boot this is every preset: let the main loop in
    };
    list->count = 1;
    read(presetpaths::unnamedPath(), &list->entries[0]);
    for (size_t i = 0; i < names.count() && list->count < UI_PRESET_CAPACITY; ++i) {
        UiPresetEntry *preset = &list->entries[list->count++];
        snprintf(preset->file_name, sizeof(preset->file_name), "%s", names[i]);
        char path[300] = {};
        presetpaths::pathForName(names[i], path, sizeof(path));
        read(path, preset);
    }
    list->omitted = static_cast<uint16_t>(names.count() + 1 - list->count);
    if (cache == nullptr)
        cache = static_cast<UiPresetList *>(heap_caps_malloc(sizeof(*cache), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (cache != nullptr) memcpy(cache, list, sizeof(*list));
    cached_content = content;
#endif
    return true;
}

extern "C" bool ui_safe_start(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return safestart::active();
#else
    return false;
#endif
}

extern "C" void ui_preset_action(UiPresetRequest *request) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    using presetactions::Result;
    static_assert(static_cast<int>(Result::NameTaken) == UI_PRESET_NAME_TAKEN &&
                      static_cast<int>(Result::Failed) == UI_PRESET_FAILED,
                  "UiPresetResult must match presetactions::Result");
    Result result = Result::Failed;
    switch (request->action) {
    case UI_PRESET_SAVE_AS: result = presetactions::saveAs(request->new_name, request->overwrite); break;
    case UI_PRESET_RENAME:
        result = presetnames::isAllowed(request->new_name) ? presetactions::rename(request->name, request->new_name)
                                                           : Result::InvalidName;
        break;
    case UI_PRESET_DUPLICATE:
        result = presetactions::duplicate(request->name, request->new_name, sizeof(request->new_name));
        break;
    case UI_PRESET_DELETE: result = presetactions::remove(request->name, true); break;
    }
    request->result = static_cast<UiPresetResult>(result);
#else
    request->result = UI_PRESET_FAILED;
#endif
}

extern "C" void ui_preset_free_name(const char *name, char *out, size_t out_size) {
    out[0] = '\0';
#if defined(CONFIG_APP_ENABLE_SYNTH)
    presetnames::List().freeName(name, out, out_size);
#else
    (void)name;
#endif
}

extern "C" uint32_t ui_preset_names_sequence(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return presetnames::gNamesSequence.load();
#else
    return 0;
#endif
}

extern "C" bool ui_list_tabs(UiTabList *list) {
    if (list == nullptr) return false;
    memset(list, 0, sizeof(*list));
#if defined(CONFIG_APP_ENABLE_SYNTH)
    const char *json = display_preset_text();
    cJSON *ui_pages = json != nullptr ? parse_json_array(json, "uiPages") : nullptr;
    cJSON *tab_order = json != nullptr ? parse_json_array(json, "uiTabOrder") : nullptr;

    // Same tabs main.js's restoreGeneratorPageStructure() builds: base sound page,
    // the extra sound pages from uiPages, then the fixed FX page.
    const char *ids[UI_TAB_CAPACITY] = {"generator"};
    const char *titles[UI_TAB_CAPACITY] = {"Sound Generation"};
    size_t tab_count = 1;
    auto find_tab = [&](const char *id) {
        for (size_t i = 0; i < tab_count; ++i)
            if (strcmp(ids[i], id) == 0) return i;
        return tab_count;
    };
    cJSON *entry;
    cJSON_ArrayForEach(entry, ui_pages) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "id"));
        const char *title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "title"));
        if (id == nullptr) continue;
        const bool has_title = title != nullptr && title[0] != '\0';
        if (strcmp(id, "generator") == 0) {
            if (has_title) titles[0] = title;
            continue;
        }
        if (strcmp(id, "fx") == 0 || find_tab(id) < tab_count || tab_count >= UI_TAB_CAPACITY - 1) continue;
        ids[tab_count] = id;
        titles[tab_count++] = has_title ? title : id;
    }
    ids[tab_count] = "fx";
    titles[tab_count++] = "FX & Masteroutput";

    // restorePageTabOrder(): tabs named in uiTabOrder first, then any it left out.
    bool added[UI_TAB_CAPACITY] = {};
    auto add_tab = [&](size_t i) {
        if (i >= tab_count || added[i]) return;
        added[i] = true;
        snprintf(list->ids[list->count], sizeof(list->ids[0]), "%s", ids[i]);
        snprintf(list->titles[list->count++], sizeof(list->titles[0]), "%s", titles[i]);
    };
    cJSON_ArrayForEach(entry, tab_order) {
        const char *id = cJSON_GetStringValue(entry);
        if (id != nullptr) add_tab(find_tab(id));
    }
    for (size_t i = 0; i < tab_count; ++i) add_tab(i);

    cJSON_Delete(ui_pages);
    cJSON_Delete(tab_order);
    return true;
#else
    return false;
#endif
}

extern "C" bool ui_list_page_controls(const char *page_id, UiPageControls *out) {
    if (page_id == nullptr || out == nullptr) return false;
    out->count = 0;
    out->has_layout = false;
    out->item_count = 0;
#if defined(CONFIG_APP_ENABLE_SYNTH)
    const char *json = display_preset_text();
    if (json == nullptr) return false;
    const char *end = json + strlen(json);
    const char *pages = find_json_value(json, end, "pages");
    const char *pages_end = pages != nullptr && *pages == '{' ? skip_json_container(pages, end) : nullptr;
    std::vector<UiPageControl> views;
    if (pages_end != nullptr) {
        add_section_controls(pages, pages_end, "generator", page_id, out, views);
        add_section_controls(pages, pages_end, "fx", page_id, out, views);
    }
    // Reading order of the browser canvas: top to bottom, then left to right.
    std::stable_sort(out->controls, out->controls + out->count, [](const UiPageControl &a, const UiPageControl &b) {
        return a.ui_y != b.ui_y ? a.ui_y < b.ui_y : a.ui_x < b.ui_x;
    });
    read_page_layout(json, end, page_id, out, views);
    return true;
#else
    return false;
#endif
}

// Applies a touch change exactly like the browser's live knob/button edit: the same
// "paramUpdate" frame goes onto the render task's live-param queue.
extern "C" bool ui_send_control_param(const char *widget_id, uint8_t kind, uint8_t control_index, const char *key,
                                       float value) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    QueueHandle_t queue = Feature::Synth::live_param_queue();
    if (queue == nullptr || widget_id == nullptr || key == nullptr) return false;
    char index[24] = {}; // an Up/Down button is a single control without an index
    if (kind == UI_CONTROL_KNOB || kind == UI_CONTROL_BUTTON)
        snprintf(index, sizeof(index), "\"%s\":%u,", kind == UI_CONTROL_BUTTON ? "buttonIndex" : "knobIndex",
                 static_cast<unsigned>(control_index + 1));
    else if (kind == UI_CONTROL_GRID || kind == UI_CONTROL_STEPS)
        snprintf(index, sizeof(index), "\"patternIndex\":%u,", static_cast<unsigned>(control_index));
    char body[160] = {};
    snprintf(body, sizeof(body), "\"widgetId\":\"%s\",\"params\":{%s\"%s\":%g}}", widget_id, index, key,
             static_cast<double>(value));
    char json[liveparam::kMaxJsonLen] = {};
    snprintf(json, sizeof(json), "{\"type\":\"paramUpdate\",%s", body);
    if (!liveparam::post(queue, cJSON_Parse(json))) return false;
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    // Open browsers mirror the touch change (main.js applyDeviceParamUpdate) without echoing it back.
    snprintf(json, sizeof(json), "{\"type\":\"deviceParamUpdate\",%s", body);
    Feature::Synth::broadcast_json(json);
#endif
    return true;
#else
    (void)widget_id;
    (void)kind;
    (void)control_index;
    (void)key;
    (void)value;
    return false;
#endif
}

extern "C" void ui_watch_widgets(const char *const *widget_ids, uint8_t count) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::engine().watchWidgets(widget_ids, count);
#endif
}

extern "C" bool ui_read_widget_view(uint8_t slot, const char *widget_id, WidgetView *out, uint32_t *sequence) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return Feature::Synth::engine().readWidgetView(slot, widget_id, *out, *sequence);
#else
    return false;
#endif
}

extern "C" float ui_vu_level(const char *widget_id) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return Feature::Synth::engine().meterLevel(widget_id);
#else
    (void)widget_id;
    return 0.0f;
#endif
}

extern "C" bool ui_synth_load_preset(const char *name) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    return name != nullptr && name[0] != '\0' ? Feature::Synth::request_preset_name(name)
                                                : Feature::Synth::request_current_preset();
#else
    (void)name;
    return false;
#endif
}

extern "C" int ui_update_progress(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH) && defined(CONFIG_APP_ENABLE_WEBSERVER)
    return Feature::Update::g_progress.load();
#else
    return -1;
#endif
}

extern "C" void ui_synth_panic(void) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::engine().requestPanic();
#endif
}

static_assert(1 << UI_MIDI_COMPUTER_PORT == Feature::Midi::kComputerPort &&
              1 << UI_MIDI_EXTERNAL_CLOCK == Feature::Midi::kExternalClock &&
              1 << UI_MIDI_SEND_CLOCK == Feature::Midi::kSendClock && 1 << UI_MIDI_SEND_PLAYED == Feature::Midi::kSendPlayed &&
              1 << UI_MIDI_THRU == Feature::Midi::kThru && 1 << UI_MIDI_CC_FEEDBACK == Feature::Midi::kCcFeedback &&
              1 << UI_MIDI_PROGRAM_CHANGE == Feature::Midi::kProgramChange);

extern "C" void ui_transport_run(bool run) { synth::transport().requestRun(run); }

extern "C" uint8_t ui_midi_switches(void) { return Feature::Midi::flags(); }

extern "C" void ui_midi_switch_set(UiMidiSwitch which, bool on) {
    const auto mask = static_cast<uint8_t>(1u << which);
    Feature::Midi::change(mask, on ? mask : 0);
}

extern "C" int ui_midi_program_channel(void) { return Feature::Midi::program_channel(); }

extern "C" void ui_midi_program_channel_set(int channel) { Feature::Midi::set_program_channel(channel); }

extern "C" bool ui_midi_has_computer_port(void) { return Feature::Midi::kHasComputerPort; }

extern "C" bool ui_midi_computer_port_active(void) { return Feature::Midi::computer_port_active(); }

extern "C" void ui_restart(bool for_flashing) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::restart_soon(for_flashing);
#endif
}

extern "C" void ui_send_midi(uint8_t status, uint8_t data1, uint8_t data2) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    Feature::Synth::dispatch_midi(status, data1, data2);
    Feature::Midi::played(status, data1, data2);
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    Feature::Synth::broadcast_midi_event(status, data1, data2);
#endif
#endif
}

extern "C" uint16_t ui_scale_mask(uint8_t scale) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    if (scale < std::size(nodes::quantizer::kScaleMasks)) return nodes::quantizer::kScaleMasks[scale];
#endif
    return 0xFFF;
}

namespace {
constexpr const char *kPlaySettingsFile = "/littlefs/PlayPage.bin";
}

extern "C" bool ui_play_settings_load(void *data, size_t size) {
    FILE *file = fopen(kPlaySettingsFile, "rb");
    if (file == nullptr) return false;
    const bool ok = fread(data, 1, size, file) == size;
    fclose(file);
    return ok;
}

extern "C" void ui_play_settings_store(char *data, size_t size) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    // Written once the output is silent: flash writes stop the audio.
    if (presetcache::stage(kPlaySettingsFile, data, size)) return;
#endif
    heap_caps_free(data);
}

extern "C" void ui_synth_step_preset(int direction) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    if (Feature::Synth::s_presetNavQueue == nullptr) return;
    const int step = direction < 0 ? -1 : 1;
    xQueueOverwrite(Feature::Synth::s_presetNavQueue, &step);
#endif
}

extern "C" void app_main(void) {
    // cJSON documents go to PSRAM. malloc() serves anything below 16 KB from internal RAM first
    // (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL), so parsing a large preset - thousands of small nodes,
    // while the previous graph still exists - drained the internal heap to a few bytes. Drivers
    // that need internal/DMA memory (ESP-Hosted SDIO, Wi-Fi) then failed: the network stalled on
    // every preset reload, e.g. after each structural edit from the editor or MCP.
    static cJSON_Hooks psramHooks = {
        [](size_t size) -> void * {
            return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
        },
        [](void *ptr) { heap_caps_free(ptr); },
    };
    cJSON_InitHooks(&psramHooks);

    App::register_callbacks();
    App::init();
    App::start_background_tasks();
#if defined(CONFIG_APP_ENABLE_SYNTH) && !defined(CONFIG_APP_ENABLE_LVGL)
    Feature::Panel::detail::s_read_first_page = [](panel::Page &page) {
        static auto *tabs = static_cast<UiTabList *>(heap_caps_calloc(1, sizeof(UiTabList), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        static auto *controls = static_cast<UiPageControls *>(heap_caps_calloc(1, sizeof(UiPageControls), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (tabs == nullptr || controls == nullptr || !ui_list_tabs(tabs) || tabs->count == 0 ||
            !ui_list_page_controls(tabs->ids[0], controls)) return;
        for (uint16_t i = 0; i < controls->count; ++i) {
            const UiPageControl &c = controls->controls[i];
            if (c.kind == UI_CONTROL_KNOB || c.kind == UI_CONTROL_BUTTON)
                page.add(c.widget_id, c.control_index % synth::kKnobControlMax, c.kind == UI_CONTROL_BUTTON);
        }
    };
#endif

#if (defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2)) || \
    defined(CONFIG_APP_ENABLE_SYNTH)
    uint32_t seconds = 0;
#if defined(CONFIG_APP_ENABLE_SYNTH)
    uint8_t synthTicks = 0;
#endif
    while (true) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
        vTaskDelay(pdMS_TO_TICKS(50));
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
        Feature::Synth::broadcast_cv_status_tick();
        Feature::Synth::broadcast_sampler_status_tick();
        Feature::Synth::broadcast_midi_tick();
        Feature::Synth::broadcast_clock_tick();
#endif
        Feature::Synth::log_midi_cc_debug_tick();
        Feature::Synth::log_render_diagnostics_tick();
        if (++synthTicks < 20) continue;
        synthTicks = 0;
#else
        vTaskDelay(pdMS_TO_TICKS(1000));
#endif
        ++seconds;
#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2)
        if (seconds % 5 == 0) {
            App::log_usb_audio_stats_tick();
        }
#endif
#if defined(CONFIG_APP_ENABLE_SYNTH) && defined(CONFIG_APP_ENABLE_WEBSERVER)
        Feature::Synth::broadcast_status_tick();
#endif
#if defined(CONFIG_APP_ENABLE_SYNTH)
        // Real DMA-ring underrun log + reset-on-reload/Panic - kept off the web-server gate
        // above so it still shows up on the serial log with no browser/UI involved.
        Feature::Synth::dma_underrun_tick();
        // Native P0 baseline diagnostic (documentation/native-synth-
        // optimization-plan-2026-09-09.md) - off the render task on
        // purpose, see log_p0_baseline_tick()'s comment (synth_manager.hpp).
        // if (seconds % 2 == 0) {
        //     Feature::Synth::log_p0_baseline_tick();
        // }
#endif
    }
#endif
}
