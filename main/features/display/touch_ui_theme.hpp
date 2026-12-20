#pragma once

// Look of the touch UI: anthracite panels, amber controls, cyan displays. Ported from
// ESamPler-P4 (main/ui/ui_theme.c) - without its shadows (every extra redraw on the LVGL core
// costs the audio render, see update_runtime_labels() in touch_ui.cpp) and without its ui_px()
// scaling: all sizes are the fixed pixel sizes of the 800x480 layout, larger panels just get
// more room.
//
// Colour roles: amber = something you operate or that is active, cyan = read-only display,
// red = PANIC only.

#include "lvgl.h"

#define UI_C_BG lv_color_hex(0x0b0d10)
#define UI_C_PANEL lv_color_hex(0x181b20)
#define UI_C_RAISED lv_color_hex(0x262a31)
#define UI_C_LINE lv_color_hex(0x2c323b)
#define UI_C_GROOVE lv_color_hex(0x07080a)
#define UI_C_TEXT lv_color_hex(0xe6e8eb)
#define UI_C_DIM lv_color_hex(0x8b94a1)
#define UI_C_ACCENT lv_color_hex(0xff8c1a)
#define UI_C_LCD lv_color_hex(0x5cf2ff)
#define UI_C_LCD_BG lv_color_hex(0x0a1c1f)
#define UI_C_LCD_LINE lv_color_hex(0x1c3a3f)
#define UI_C_PANIC lv_color_hex(0xf32121)

namespace uitheme {

struct Styles {
    lv_style_t card, scroll;
    lv_style_t btn, btn_pr, btn_on, btn_off;
    lv_style_t bar, bar_ind;
    lv_style_t sw, sw_ind, sw_on, sw_knob;
    lv_style_t table, cell, cell_pr;
    lv_style_t text, text_focus, text_hint;
    lv_style_t kb, key, key_pr, key_ctrl;
    lv_style_t box, box_head, backdrop, list, list_btn, list_btn_pr;
    lv_style_t chart;
};

// lv_part_t | lv_state_t without C++20's enum-mixing warning.
constexpr lv_style_selector_t part_state(lv_part_t part, lv_state_t state)
{
    return static_cast<lv_style_selector_t>(part) | static_cast<lv_style_selector_t>(state);
}

inline Styles &styles()
{
    static Styles s;
    return s;
}

inline void solid(lv_style_t *style, lv_color_t color)
{
    lv_style_set_bg_color(style, color);
    lv_style_set_bg_grad_dir(style, LV_GRAD_DIR_NONE);
    lv_style_set_bg_opa(style, LV_OPA_COVER);
}

inline void gradient(lv_style_t *style, uint32_t top, uint32_t bottom)
{
    lv_style_set_bg_color(style, lv_color_hex(top));
    lv_style_set_bg_grad_color(style, lv_color_hex(bottom));
    lv_style_set_bg_grad_dir(style, LV_GRAD_DIR_VER);
    lv_style_set_bg_opa(style, LV_OPA_COVER);
}

inline void init_styles()
{
    Styles &s = styles();

    lv_style_init(&s.card);
    gradient(&s.card, 0x181b20, 0x121519);
    lv_style_set_border_color(&s.card, UI_C_LINE);
    lv_style_set_border_width(&s.card, 1);
    lv_style_set_radius(&s.card, 4);
    lv_style_set_pad_all(&s.card, 0);
    lv_style_set_shadow_width(&s.card, 0);
    lv_style_set_text_color(&s.card, UI_C_TEXT);

    lv_style_init(&s.scroll);
    lv_style_set_bg_color(&s.scroll, UI_C_ACCENT);
    lv_style_set_bg_opa(&s.scroll, LV_OPA_60);
    lv_style_set_width(&s.scroll, 4);
    lv_style_set_radius(&s.scroll, 2);

    lv_style_init(&s.btn); // a raised hardware button
    gradient(&s.btn, 0x30353d, 0x1f2328);
    lv_style_set_border_color(&s.btn, lv_color_hex(0x434a55));
    lv_style_set_border_width(&s.btn, 1);
    lv_style_set_radius(&s.btn, 6);
    lv_style_set_shadow_width(&s.btn, 0);
    lv_style_set_text_color(&s.btn, UI_C_TEXT);
    lv_style_init(&s.btn_pr);
    gradient(&s.btn_pr, 0x1b1e23, 0x262b32);
    lv_style_set_border_color(&s.btn_pr, UI_C_ACCENT);
    lv_style_init(&s.btn_on); // lit: amber frame and text
    gradient(&s.btn_on, 0x3a2a18, 0x241a10);
    lv_style_set_border_color(&s.btn_on, UI_C_ACCENT);
    lv_style_set_border_width(&s.btn_on, 2);
    lv_style_set_text_color(&s.btn_on, UI_C_ACCENT);
    lv_style_init(&s.btn_off);
    lv_style_set_opa(&s.btn_off, LV_OPA_40);

    lv_style_init(&s.bar); // read-only meter: cyan in a groove
    solid(&s.bar, UI_C_GROOVE);
    lv_style_set_radius(&s.bar, 2);
    lv_style_init(&s.bar_ind);
    solid(&s.bar_ind, UI_C_LCD);
    lv_style_set_radius(&s.bar_ind, 2);

    lv_style_init(&s.sw); // a square slide switch
    solid(&s.sw, UI_C_GROOVE);
    lv_style_set_border_color(&s.sw, UI_C_LINE);
    lv_style_set_border_width(&s.sw, 1);
    lv_style_set_radius(&s.sw, 3);
    lv_style_init(&s.sw_ind);
    lv_style_set_radius(&s.sw_ind, 3);
    lv_style_init(&s.sw_on);
    solid(&s.sw_on, UI_C_ACCENT);
    lv_style_init(&s.sw_knob);
    gradient(&s.sw_knob, 0xe4e7eb, 0x7d848e);
    lv_style_set_border_color(&s.sw_knob, lv_color_hex(0x15181c));
    lv_style_set_border_width(&s.sw_knob, 1);
    lv_style_set_radius(&s.sw_knob, 2);
    lv_style_set_pad_all(&s.sw_knob, -3);
    lv_style_set_shadow_width(&s.sw_knob, 0);

    lv_style_init(&s.table);
    solid(&s.table, UI_C_PANEL);
    lv_style_set_border_width(&s.table, 0);
    lv_style_set_radius(&s.table, 0);
    lv_style_set_pad_all(&s.table, 0);
    lv_style_set_text_color(&s.table, UI_C_TEXT);
    lv_style_init(&s.cell);
    solid(&s.cell, UI_C_PANEL);
    lv_style_set_border_color(&s.cell, UI_C_LINE);
    lv_style_set_border_width(&s.cell, 1);
    lv_style_set_border_side(&s.cell, LV_BORDER_SIDE_BOTTOM);
    lv_style_set_text_color(&s.cell, UI_C_TEXT);
    lv_style_set_pad_hor(&s.cell, 8);
    lv_style_set_pad_ver(&s.cell, 10);
    lv_style_init(&s.cell_pr);
    solid(&s.cell_pr, UI_C_ACCENT);
    lv_style_set_text_color(&s.cell_pr, lv_color_black());

    lv_style_init(&s.text);
    solid(&s.text, UI_C_GROOVE);
    lv_style_set_border_color(&s.text, UI_C_LINE);
    lv_style_set_border_width(&s.text, 1);
    lv_style_set_radius(&s.text, 4);
    lv_style_set_text_color(&s.text, UI_C_TEXT);
    lv_style_init(&s.text_focus);
    lv_style_set_border_color(&s.text_focus, UI_C_ACCENT);
    lv_style_init(&s.text_hint);
    lv_style_set_text_color(&s.text_hint, UI_C_DIM);

    lv_style_init(&s.kb);
    solid(&s.kb, UI_C_PANEL);
    lv_style_set_border_width(&s.kb, 0);
    lv_style_set_radius(&s.kb, 0);
    lv_style_set_pad_all(&s.kb, 4);
    lv_style_set_pad_gap(&s.kb, 4);
    lv_style_init(&s.key);
    gradient(&s.key, 0x30353d, 0x1f2328);
    lv_style_set_border_color(&s.key, lv_color_hex(0x434a55));
    lv_style_set_border_width(&s.key, 1);
    lv_style_set_radius(&s.key, 6);
    lv_style_set_shadow_width(&s.key, 0);
    lv_style_set_text_color(&s.key, UI_C_TEXT);
    lv_style_init(&s.key_ctrl); // shift, mode, enter ...
    solid(&s.key_ctrl, UI_C_RAISED);
    lv_style_set_text_color(&s.key_ctrl, UI_C_ACCENT);
    lv_style_init(&s.key_pr);
    solid(&s.key_pr, UI_C_ACCENT);
    lv_style_set_text_color(&s.key_pr, lv_color_black());

    lv_style_init(&s.box); // popup
    solid(&s.box, UI_C_PANEL);
    lv_style_set_border_color(&s.box, UI_C_ACCENT);
    lv_style_set_border_width(&s.box, 1);
    lv_style_set_radius(&s.box, 8);
    lv_style_set_shadow_width(&s.box, 0);
    lv_style_set_text_color(&s.box, UI_C_TEXT);
    lv_style_init(&s.box_head);
    solid(&s.box_head, lv_color_hex(0x1c1f24));
    lv_style_set_text_color(&s.box_head, UI_C_ACCENT);
    lv_style_init(&s.backdrop); // dims the screen behind a popup
    lv_style_set_bg_color(&s.backdrop, lv_color_black());
    lv_style_set_bg_opa(&s.backdrop, LV_OPA_60);
    lv_style_init(&s.list);
    solid(&s.list, UI_C_GROOVE);
    lv_style_set_border_color(&s.list, UI_C_LINE);
    lv_style_set_border_width(&s.list, 1);
    lv_style_set_radius(&s.list, 6);
    lv_style_set_pad_all(&s.list, 0);
    lv_style_init(&s.list_btn);
    lv_style_set_bg_opa(&s.list_btn, LV_OPA_TRANSP);
    lv_style_set_border_color(&s.list_btn, UI_C_LINE);
    lv_style_set_border_width(&s.list_btn, 1);
    lv_style_set_border_side(&s.list_btn, LV_BORDER_SIDE_BOTTOM);
    lv_style_set_text_color(&s.list_btn, UI_C_TEXT);
    lv_style_init(&s.list_btn_pr);
    solid(&s.list_btn_pr, UI_C_ACCENT);
    lv_style_set_text_color(&s.list_btn_pr, lv_color_black());

    lv_style_init(&s.chart); // a cyan-on-black display
    solid(&s.chart, UI_C_LCD_BG);
    lv_style_set_border_color(&s.chart, UI_C_LCD_LINE);
    lv_style_set_border_width(&s.chart, 1);
    lv_style_set_radius(&s.chart, 4);
    lv_style_set_line_color(&s.chart, UI_C_LCD_LINE);
}

// Runs for every widget created after ui_theme_init(), on top of LVGL's dark default theme.
// Plain lv_obj containers are deliberately left alone (the boot splash and the mouse cursor are
// such objects) - panels take their look from ui_card() instead.
inline void apply(lv_theme_t *, lv_obj_t *obj)
{
    Styles &s = styles();
    if (lv_obj_get_parent(obj) == nullptr) return; // a screen
    if (lv_obj_check_type(obj, &lv_button_class)) {
        lv_obj_add_style(obj, &s.btn, 0);
        lv_obj_add_style(obj, &s.btn_pr, LV_STATE_PRESSED);
        lv_obj_add_style(obj, &s.btn_on, LV_STATE_CHECKED);
        lv_obj_add_style(obj, &s.btn_off, LV_STATE_DISABLED);
    } else if (lv_obj_check_type(obj, &lv_bar_class)) {
        lv_obj_add_style(obj, &s.bar, 0);
        lv_obj_add_style(obj, &s.bar_ind, LV_PART_INDICATOR);
    } else if (lv_obj_check_type(obj, &lv_switch_class)) {
        lv_obj_add_style(obj, &s.sw, 0);
        lv_obj_add_style(obj, &s.sw_ind, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &s.sw_on, part_state(LV_PART_INDICATOR, LV_STATE_CHECKED));
        lv_obj_add_style(obj, &s.sw_knob, LV_PART_KNOB);
    } else if (lv_obj_check_type(obj, &lv_table_class)) {
        lv_obj_add_style(obj, &s.table, 0);
        lv_obj_add_style(obj, &s.scroll, LV_PART_SCROLLBAR);
        lv_obj_add_style(obj, &s.cell, LV_PART_ITEMS);
        lv_obj_add_style(obj, &s.cell_pr, part_state(LV_PART_ITEMS, LV_STATE_PRESSED));
    } else if (lv_obj_check_type(obj, &lv_textarea_class)) {
        lv_obj_add_style(obj, &s.text, 0);
        lv_obj_add_style(obj, &s.text_focus, LV_STATE_FOCUSED);
        lv_obj_add_style(obj, &s.text_hint, LV_PART_TEXTAREA_PLACEHOLDER);
    } else if (lv_obj_check_type(obj, &lv_keyboard_class)) {
        lv_obj_add_style(obj, &s.kb, 0);
        lv_obj_add_style(obj, &s.key, LV_PART_ITEMS);
        lv_obj_add_style(obj, &s.key_ctrl, part_state(LV_PART_ITEMS, LV_STATE_CHECKED));
        lv_obj_add_style(obj, &s.key_pr, part_state(LV_PART_ITEMS, LV_STATE_PRESSED));
    } else if (lv_obj_check_type(obj, &lv_msgbox_class)) {
        lv_obj_add_style(obj, &s.box, 0);
    } else if (lv_obj_check_type(obj, &lv_msgbox_header_class)) {
        lv_obj_add_style(obj, &s.box_head, 0);
    } else if (lv_obj_check_type(obj, &lv_msgbox_backdrop_class)) {
        lv_obj_add_style(obj, &s.backdrop, 0);
    } else if (lv_obj_check_type(obj, &lv_list_class)) {
        lv_obj_add_style(obj, &s.list, 0);
        lv_obj_add_style(obj, &s.scroll, LV_PART_SCROLLBAR);
    } else if (lv_obj_check_type(obj, &lv_list_button_class)) {
        lv_obj_add_style(obj, &s.list_btn, 0);
        lv_obj_add_style(obj, &s.list_btn_pr, LV_STATE_PRESSED);
    } else if (lv_obj_check_type(obj, &lv_chart_class)) {
        lv_obj_add_style(obj, &s.chart, 0);
    }
}

} // namespace uitheme

// Call once, before the first widget of the UI is created.
inline void ui_theme_init(lv_display_t *display)
{
    uitheme::init_styles();
    lv_theme_t *base = lv_theme_default_init(display, UI_C_ACCENT, UI_C_LCD, true, LV_FONT_DEFAULT);
    lv_theme_t *theme = lv_theme_create();
    lv_theme_copy(theme, base);
    lv_theme_set_parent(theme, base);
    lv_theme_set_apply_cb(theme, uitheme::apply);
    lv_display_set_theme(display, theme);
}

// Screen background: a dark vertical fade.
inline void ui_screen_style(lv_obj_t *screen)
{
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x15181d), 0);
    lv_obj_set_style_bg_grad_color(screen, UI_C_BG, 0);
    lv_obj_set_style_bg_grad_dir(screen, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, UI_C_TEXT, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
}

// Layout container: no look, no scrolling, as large as its content (an empty one is 0 x 0, not
// lv_obj's 130 px default - that would blow up the row of a flex spacer).
inline lv_obj_t *ui_box(lv_obj_t *parent)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    return box;
}

// ui_box() that lays its children out in a row or a column.
inline lv_obj_t *ui_flex(lv_obj_t *parent, lv_flex_flow_t flow, int32_t gap,
                         lv_flex_align_t cross = LV_FLEX_ALIGN_CENTER)
{
    lv_obj_t *box = ui_box(parent);
    lv_obj_set_flex_flow(box, flow);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, cross, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(box, gap, 0);
    lv_obj_set_style_pad_column(box, gap, 0);
    return box;
}

// Gives a plain object the panel look (and the amber scrollbar).
inline void ui_card(lv_obj_t *obj)
{
    lv_obj_add_style(obj, &uitheme::styles().card, 0);
    lv_obj_add_style(obj, &uitheme::styles().scroll, LV_PART_SCROLLBAR);
}

inline lv_obj_t *ui_label(lv_obj_t *parent, const char *text, const lv_font_t *font)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, text);
    return label;
}

// A label that always is exactly one text line of `width`: longer text is cut, never wrapped.
inline lv_obj_t *ui_line(lv_obj_t *parent, const lv_font_t *font, int32_t width,
                         lv_text_align_t align = LV_TEXT_ALIGN_LEFT)
{
    lv_obj_t *label = ui_label(parent, "", font);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_size(label, width, lv_font_get_line_height(font));
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

// A button with a centred caption. The caption is the button's child 0.
inline lv_obj_t *ui_button(lv_obj_t *parent, const char *text, const lv_font_t *font = LV_FONT_DEFAULT)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_center(ui_label(button, text, font));
    return button;
}

// A cyan-on-black display box.
inline lv_obj_t *ui_lcd(lv_obj_t *parent)
{
    lv_obj_t *lcd = ui_box(parent);
    lv_obj_set_style_bg_color(lcd, UI_C_LCD_BG, 0);
    lv_obj_set_style_bg_grad_color(lcd, lv_color_hex(0x04090a), 0);
    lv_obj_set_style_bg_grad_dir(lcd, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(lcd, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(lcd, UI_C_LCD_LINE, 0);
    lv_obj_set_style_border_width(lcd, 1, 0);
    lv_obj_set_style_radius(lcd, 4, 0);
    lv_obj_set_style_pad_hor(lcd, 8, 0);
    lv_obj_set_style_text_color(lcd, UI_C_LCD, 0);
    return lcd;
}
