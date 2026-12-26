#pragma once

// The three reusable cards of the touch UI: a Knob (bar), a MidiButton and an envelope curve.
// Used for the page controls inside the main window (PageControlsView.h) and for the activity
// popup on the top layer (KnobActivityOverlay.h). Fixed pixel sizes on every display.

#include "lvgl.h"
#include "touch_ui.hpp"
#include "touch_ui_theme.hpp"

constexpr int32_t kUiCardWidth = 155;    // Knob and MidiButton card
constexpr int32_t kUiCardHeight = 95;
constexpr int32_t kUiEnvelopeWidth = 200;
constexpr int32_t kUiEnvelopeHeight = 150;

struct UiKnobCard {
    lv_obj_t *root, *bar, *value, *nodeValue, *name, *device, *port;
};
struct UiButtonCard {
    lv_obj_t *root, *button, *value, *nodeValue, *name, *device, *port;
};
struct UiEnvelopeCard {
    lv_obj_t *root, *name, *chart;
};

namespace uiwidgets {

constexpr int32_t kControlWidth = kUiCardWidth - 4; // bar / button, inside the card's 1 px frame
constexpr int32_t kControlHeight = 45;

inline lv_obj_t *card_root(lv_obj_t *parent, int32_t width, int32_t height)
{
    lv_obj_t *root = ui_box(parent);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(root, width, height);
    return root;
}

// Raw value (left) and node value (right), drawn over the bar / button.
inline void value_lines(lv_obj_t *root, lv_obj_t *&value, lv_obj_t *&nodeValue, lv_text_align_t valueAlign)
{
    const lv_font_t *font = &lv_font_montserrat_24;
    const int32_t y = 1 + (kControlHeight - lv_font_get_line_height(font)) / 2;
    value = ui_line(root, font, 72, valueAlign);
    lv_obj_set_pos(value, 6, y);
    nodeValue = ui_line(root, font, 70, valueAlign == LV_TEXT_ALIGN_LEFT ? LV_TEXT_ALIGN_RIGHT : valueAlign);
    lv_obj_set_pos(nodeValue, kUiCardWidth - 2 - 6 - 70, y);
}

// Control name, target device and target port below the bar / button.
inline void caption_lines(lv_obj_t *root, lv_obj_t *&name, lv_obj_t *&device, lv_obj_t *&port)
{
    const lv_font_t *font = &lv_font_montserrat_16;
    lv_obj_t **lines[] = {&name, &device, &port};
    int32_t y = 1 + kControlHeight;
    for (lv_obj_t **line : lines) {
        *line = ui_line(root, font, kControlWidth, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_pos(*line, 1, y);
        y += 15;
    }
    lv_obj_set_style_text_color(device, UI_C_DIM, 0);
    lv_obj_set_style_text_color(port, UI_C_DIM, 0);
}

} // namespace uiwidgets

// Bar fill, darkened so the value text on top of it stays readable.
inline void ui_bar_color(lv_obj_t *bar, lv_color_t color)
{
    lv_obj_set_style_bg_color(bar, lv_color_mix(color, UI_C_GROOVE, 150), LV_PART_INDICATOR);
}

inline void ui_button_color(lv_obj_t *button, lv_color_t color)
{
    lv_obj_set_style_bg_color(button, color, 0);
}

// Knob: the bar shows (and, when made clickable, takes) the raw value 0..127.
inline UiKnobCard ui_knob_card(lv_obj_t *parent)
{
    UiKnobCard card{};
    card.root = uiwidgets::card_root(parent, kUiCardWidth, kUiCardHeight);
    ui_card(card.root);
    card.bar = lv_bar_create(card.root);
    lv_obj_set_pos(card.bar, 1, 1);
    lv_obj_set_size(card.bar, uiwidgets::kControlWidth, uiwidgets::kControlHeight);
    lv_bar_set_range(card.bar, 0, 127);
    ui_bar_color(card.bar, UI_C_ACCENT); // amber = operable
    uiwidgets::value_lines(card.root, card.value, card.nodeValue, LV_TEXT_ALIGN_LEFT);
    uiwidgets::caption_lines(card.root, card.name, card.device, card.port);
    return card;
}

inline UiButtonCard ui_button_card(lv_obj_t *parent)
{
    UiButtonCard card{};
    card.root = uiwidgets::card_root(parent, kUiCardWidth, kUiCardHeight);
    ui_card(card.root);
    card.button = lv_button_create(card.root);
    lv_obj_set_pos(card.button, 1, 1);
    lv_obj_set_size(card.button, uiwidgets::kControlWidth, uiwidgets::kControlHeight);
    // The value labels are siblings on top of the button (not clickable, so touches reach it).
    uiwidgets::value_lines(card.root, card.value, card.nodeValue, LV_TEXT_ALIGN_CENTER);
    uiwidgets::caption_lines(card.root, card.name, card.device, card.port);
    return card;
}

inline void ui_fill_rect(lv_layer_t *layer, const lv_area_t &area, lv_color_t color, int32_t radius = 0)
{
    const lv_area_t &clip = layer->_clip_area;
    if (area.x2 < clip.x1 || area.x1 > clip.x2 || area.y2 < clip.y1 || area.y1 > clip.y2) return;
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = color;
    dsc.radius = radius;
    lv_draw_rect(layer, &dsc, &area);
}

// Rectangle inside `box`: `from`..`to` along the travel (left to right or bottom to top) and
// `offset`..`offset + size - 1` across it.
inline lv_area_t ui_travel_area(const lv_area_t &box, bool vertical, int32_t from, int32_t to, int32_t offset, int32_t size)
{
    if (vertical) return {box.x1 + offset, box.y2 - to, box.x1 + offset + size - 1, box.y2 - from};
    return {box.x1 + from, box.y1 + offset, box.x1 + to, box.y1 + offset + size - 1};
}

// Mixing desk fader: a thin groove with a flat cap, 11 scale marks on both sides when there is
// room. Drawn by hand so that a move only redraws the stretch between the old and the new cap.
struct UiFader {
    static constexpr int32_t kCapLength = 16; // along the travel
    static constexpr int32_t kPad = kCapLength / 2 + 1;
    lv_area_t box;
    bool vertical;
    int32_t length, across, cap;

    explicit UiFader(const lv_obj_t *obj)
    {
        lv_obj_get_coords(obj, &box);
        const int32_t width = lv_area_get_width(&box), height = lv_area_get_height(&box);
        vertical = height > width;
        length = vertical ? height : width;
        across = vertical ? width : height;
        cap = LV_MIN(32, across - 4);
    }
    int32_t position(int32_t raw) const { return kPad + (length - 1 - 2 * kPad) * raw / 127; }
    int32_t raw(const lv_point_t &point) const
    {
        const int32_t at = vertical ? box.y2 - point.y : point.x - box.x1;
        return LV_CLAMP(0, (at - kPad) * 127 / LV_MAX(length - 1 - 2 * kPad, 1), 127);
    }
    lv_area_t capArea(int32_t from, int32_t to) const
    {
        return ui_travel_area(box, vertical, position(from) - kCapLength / 2, position(to) + kCapLength / 2 - 1,
                              (across - cap) / 2, cap);
    }
    void draw(lv_layer_t *layer, int32_t raw, lv_color_t color) const
    {
        const int32_t middle = (across - 6) / 2, at = position(raw);
        if (across >= cap + 14 && length >= 60)
            for (int i = 0; i <= 10; ++i) {
                const int32_t mark = kPad + (length - 1 - 2 * kPad) * i / 10;
                const lv_color_t dim = lv_color_mix(UI_C_DIM, lv_color_hex(0x15181c), 130);
                ui_fill_rect(layer, ui_travel_area(box, vertical, mark, mark, (across - cap) / 2 - 7, 5), dim);
                ui_fill_rect(layer, ui_travel_area(box, vertical, mark, mark, (across + cap) / 2 + 2, 5), dim);
            }
        ui_fill_rect(layer, ui_travel_area(box, vertical, 0, length - 1, middle, 6), UI_C_GROOVE, 3);
        ui_fill_rect(layer, ui_travel_area(box, vertical, 1, at, middle + 1, 4), color, 2);
        const lv_area_t edge = capArea(raw, raw);
        ui_fill_rect(layer, edge, lv_color_black(), 3);
        ui_fill_rect(layer, {edge.x1 + 1, edge.y1 + 1, edge.x2 - 1, edge.y2 - 1}, UI_C_CAP, 2);
        ui_fill_rect(layer, ui_travel_area(box, vertical, at - 1, at, (across - cap) / 2 + 2, cap - 4), lv_color_hex(0x15181c));
    }
};

// VU meter as a chain of LED segments, -48..0 dB from left to right or from bottom to top.
struct UiVuMeter {
    static constexpr float kRangeDb = 48.0f;
    lv_area_t box;
    bool vertical;
    int32_t length, across, segments;

    explicit UiVuMeter(const lv_obj_t *obj)
    {
        lv_obj_get_coords(obj, &box);
        const int32_t width = lv_area_get_width(&box), height = lv_area_get_height(&box);
        vertical = height > width;
        length = vertical ? height : width;
        across = vertical ? width : height;
        segments = LV_CLAMP(3, length / 8, 48);
    }
    // Segments `first`..`last` without the gap after the last one.
    lv_area_t area(int32_t first, int32_t last) const
    {
        return ui_travel_area(box, vertical, first * length / segments + 1, (last + 1) * length / segments - 2, 2, across - 4);
    }
    void draw(lv_layer_t *layer, int32_t lit, int32_t peak) const
    {
        for (int32_t i = 0; i < segments; ++i) {
            const float top = kRangeDb * static_cast<float>(i + 1 - segments) / static_cast<float>(segments);
            const lv_color_t color = lv_color_hex(top > -3.0f ? 0xff3b30 : top > -12.0f ? 0xffc21a : 0x2ee66b);
            ui_fill_rect(layer, area(i, i), i < lit || i == peak - 1 ? color : lv_color_mix(color, lv_color_black(), 40), 1);
        }
    }
};

// Freely sized control of a page layout. The control fills the card except for one name line
// below or above it (left out where that would leave less than kMinControlHeight). Bars, faders,
// VU meters and Up/Down buttons higher than wide are vertical. A fader has its value on the side
// opposite the name; a vertical bar has only the node value; buttons have only `value`.
// The preview in lcd-layout-editor.js uses the same measures.
struct UiLayoutCard {
    lv_obj_t *root, *control, *down, *value, *nodeValue, *name;
};

inline UiLayoutCard ui_layout_card(lv_obj_t *parent, uint8_t kind, const UiLayoutItem &item)
{
    constexpr int32_t kMinControlHeight = 12;
    constexpr int32_t kMinFaderHeight = 24;
    const lv_font_t *font = ui_font(item.font), *valueFont = ui_font(item.value_font);
    UiLayoutCard card{};
    card.root = uiwidgets::card_root(parent, item.w, item.h);
    ui_card(card.root);
    if (!item.background) { // invisible instead of absent: the frame also offsets the contents
        lv_obj_set_style_bg_opa(card.root, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_opa(card.root, LV_OPA_TRANSP, 0);
    }
    const int32_t inner = item.w - 4;
    const int32_t nameHeight = lv_font_get_line_height(font), valueHeight = lv_font_get_line_height(valueFont);
    int32_t y = 1, height = item.h - 4;
    const auto line = [&](const lv_font_t *f, int32_t x, int32_t top, int32_t width, lv_text_align_t align) {
        lv_obj_t *label = ui_line(card.root, f, width, align);
        lv_obj_set_pos(label, x, top);
        return label;
    };
    // Takes one text line off the control's area.
    const auto edge_line = [&](const lv_font_t *f, int32_t lineHeight, bool top) {
        height -= lineHeight;
        lv_obj_t *label = line(f, 1, top ? y : y + height, inner, LV_TEXT_ALIGN_CENTER);
        if (top) y += lineHeight;
        return label;
    };
    if (item.name_pos != UI_NAME_NONE && height - nameHeight >= kMinControlHeight)
        card.name = edge_line(font, nameHeight, item.name_pos == UI_NAME_TOP);
    const bool fader = kind == UI_CONTROL_KNOB && item.fader;
    if (fader && item.show_value && height - valueHeight >= kMinFaderHeight)
        card.nodeValue = edge_line(valueFont, valueHeight, item.name_pos == UI_NAME_BOTTOM);
    const int32_t valueY = y + (height - valueHeight) / 2;

    if (kind == UI_CONTROL_UPDOWN) {
        const bool vertical = height > inner;
        const int32_t length = vertical ? height : inner;
        const int32_t size = item.show_value ? LV_MIN(64, length / 4) : (length - 2) / 2;
        const auto arrow = [&](const char *symbol, bool start) {
            lv_obj_t *button = ui_button(card.root, symbol, font);
            lv_obj_set_style_pad_all(button, 0, 0);
            const int32_t offset = start ? 0 : length - size;
            lv_obj_set_pos(button, vertical ? 1 : 1 + offset, vertical ? y + offset : y);
            lv_obj_set_size(button, vertical ? inner : size, vertical ? size : height);
            return button;
        };
        card.control = arrow(LV_SYMBOL_UP, vertical);
        card.down = arrow(LV_SYMBOL_DOWN, !vertical);
        if (item.show_value)
            card.value = vertical ? line(valueFont, 1, valueY, inner, LV_TEXT_ALIGN_CENTER)
                                  : line(valueFont, 1 + size, valueY, inner - 2 * size, LV_TEXT_ALIGN_CENTER);
        return card;
    }

    if (kind == UI_CONTROL_BUTTON) card.control = lv_button_create(card.root);
    else if (kind >= UI_CONTROL_VU || fader) card.control = ui_box(card.root);
    else card.control = lv_bar_create(card.root);
    lv_obj_set_pos(card.control, 1, y);
    lv_obj_set_size(card.control, inner, height);
    if (kind == UI_CONTROL_BUTTON) {
        if (item.show_value) card.value = line(valueFont, 1, valueY, inner, LV_TEXT_ALIGN_CENTER);
    } else if (kind == UI_CONTROL_KNOB && !fader) {
        lv_bar_set_range(card.control, 0, 127);
        ui_bar_color(card.control, UI_C_ACCENT);
        if (!item.show_value) return card;
        if (height > inner) {
            card.nodeValue = line(valueFont, 1, valueY, inner, LV_TEXT_ALIGN_CENTER);
        } else {
            const int32_t half = (inner - 10) / 2;
            card.value = line(valueFont, 6, valueY, half, LV_TEXT_ALIGN_LEFT);
            card.nodeValue = line(valueFont, 1 + inner - 5 - half, valueY, half, LV_TEXT_ALIGN_RIGHT);
        }
    }
    return card;
}

inline UiEnvelopeCard ui_envelope_card(lv_obj_t *parent)
{
    UiEnvelopeCard card{};
    card.root = uiwidgets::card_root(parent, kUiEnvelopeWidth, kUiEnvelopeHeight);
    const lv_font_t *font = &lv_font_montserrat_16;
    card.name = ui_line(card.root, font, kUiEnvelopeWidth, LV_TEXT_ALIGN_CENTER);
    const int32_t top = lv_font_get_line_height(font);
    card.chart = lv_chart_create(card.root);
    lv_obj_set_pos(card.chart, 0, top);
    lv_obj_set_size(card.chart, kUiEnvelopeWidth, kUiEnvelopeHeight - top);
    return card;
}
