#pragma once

// The three reusable cards of the touch UI: a Knob (bar), a MidiButton and an envelope curve.
// Used for the page controls inside the main window (PageControlsView.h) and for the activity
// popup on the top layer (KnobActivityOverlay.h). Fixed pixel sizes on every display.

#include "lvgl.h"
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
    // Amber = operable. Darkened so the white value text on top of it stays readable.
    lv_obj_set_style_bg_color(card.bar, lv_color_mix(UI_C_ACCENT, UI_C_GROOVE, 150), LV_PART_INDICATOR);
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
