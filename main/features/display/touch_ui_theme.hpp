#pragma once

// Look of the touch UI: anthracite panels, amber controls, cyan displays. Ported from
// ESamPler-P4 (main/ui/ui_theme.c) - without its colour gradients (RGB565 panels show them as
// steps), without its shadows (every extra redraw on the LVGL core
// costs the audio render, see update_runtime_labels() in touch_ui.cpp) and without its ui_px()
// scaling: all sizes are the fixed pixel sizes of the 800x480 layout, larger panels just get
// more room.
//
// Colour roles: amber = something you operate or that is active, cyan = read-only display,
// red = PANIC and deleting only.

#include <algorithm>
#include <iterator>

#include "lvgl.h"
#include "src/misc/lv_area_private.h" // lv_area_is_point_on()

#define UI_C_BG lv_color_hex(0x0b0d10)
#define UI_C_PANEL lv_color_hex(0x181b20)
#define UI_C_RAISED lv_color_hex(0x262a31)
#define UI_C_CARD lv_color_hex(0x15181c)
#define UI_C_LINE lv_color_hex(0x2c323b)
#define UI_C_GROOVE lv_color_hex(0x07080a)
#define UI_C_TEXT lv_color_hex(0xe6e8eb)
#define UI_C_DIM lv_color_hex(0x8b94a1)
#define UI_C_ACCENT lv_color_hex(0xff8c1a)
#define UI_C_LCD lv_color_hex(0x5cf2ff)
#define UI_C_LCD_BG lv_color_hex(0x0a1c1f)
#define UI_C_LCD_LINE lv_color_hex(0x1c3a3f)
#define UI_C_CAP lv_color_hex(0xc8ccd2) // fader and switch caps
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
    lv_style_t box, box_head, list, list_btn, list_btn_pr;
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

inline void init_styles()
{
    Styles &s = styles();

    lv_style_init(&s.card);
    solid(&s.card, UI_C_CARD);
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
    solid(&s.btn, lv_color_hex(0x282c33));
    lv_style_set_border_color(&s.btn, lv_color_hex(0x434a55));
    lv_style_set_border_width(&s.btn, 1);
    lv_style_set_radius(&s.btn, 6);
    lv_style_set_shadow_width(&s.btn, 0);
    lv_style_set_text_color(&s.btn, UI_C_TEXT);
    lv_style_init(&s.btn_pr);
    solid(&s.btn_pr, lv_color_hex(0x1b1e23));
    lv_style_set_border_color(&s.btn_pr, UI_C_ACCENT);
    lv_style_init(&s.btn_on); // lit: amber frame and text
    solid(&s.btn_on, lv_color_hex(0x2f2214));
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
    solid(&s.sw_knob, UI_C_CAP);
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
    solid(&s.key, lv_color_hex(0x282c33));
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

// The Montserrat sizes this firmware was built with: what the page layout editor offers.
struct UiFont {
    uint8_t size;
    const lv_font_t *font;
};
inline constexpr UiFont kUiFonts[] = {
#if LV_FONT_MONTSERRAT_12
    {12, &lv_font_montserrat_12},
#endif
#if LV_FONT_MONTSERRAT_14
    {14, &lv_font_montserrat_14},
#endif
#if LV_FONT_MONTSERRAT_16
    {16, &lv_font_montserrat_16},
#endif
#if LV_FONT_MONTSERRAT_18
    {18, &lv_font_montserrat_18},
#endif
#if LV_FONT_MONTSERRAT_24
    {24, &lv_font_montserrat_24},
#endif
#if LV_FONT_MONTSERRAT_28
    {28, &lv_font_montserrat_28},
#endif
#if LV_FONT_MONTSERRAT_30
    {30, &lv_font_montserrat_30},
#endif
#if LV_FONT_MONTSERRAT_36
    {36, &lv_font_montserrat_36},
#endif
#if LV_FONT_MONTSERRAT_40
    {40, &lv_font_montserrat_40},
#endif
#if LV_FONT_MONTSERRAT_48
    {48, &lv_font_montserrat_48},
#endif
};

inline const lv_font_t *ui_font(uint8_t size)
{
    for (const UiFont &entry : kUiFonts)
        if (entry.size == size) return entry.font;
    return LV_FONT_DEFAULT;
}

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

// Screen background: one solid colour (a fade shows visible bands in RGB565).
inline void ui_screen_style(lv_obj_t *screen)
{
    lv_obj_set_style_bg_color(screen, UI_C_BG, 0);
    lv_obj_set_style_bg_grad_dir(screen, LV_GRAD_DIR_NONE, 0);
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

// ---- Popups ----
// A popup in the middle of the display; a tap outside closes it. Redrawing the whole screen at
// once competes with the audio render for the memory bus and the cache and is heard as
// dropouts, so two things are different from lv_msgbox_create(nullptr):
// - no backdrop that dims the screen: the box itself takes the taps around it, and only its
//   own area is drawn;
// - that area is not drawn at once but in strips, one per ui_popup_tick(). Measured with ten
//   held notes of a six-operator FM preset, underruns on opening / closing the full-size
//   envelope popup: 42 / 22 with the backdrop, 36 / 21 without it, 20 / 2 with 96 pixel strips,
//   none with 48 pixel strips.
// Build one with ui_popup(), fill the box, then ui_popup_show(). Close it with
// ui_popup_close() or ui_popup_close_async() only.
namespace uipopup {
constexpr int32_t kStripHeight = 48;

struct Pending {
    lv_area_t areas[4];
    uint8_t count;
};
inline Pending &pending() { static Pending p{}; return p; }

inline void redraw(const lv_area_t &area)
{
    Pending &p = pending();
    for (uint8_t i = 0; i < p.count; ++i)
        if (lv_area_is_in(&area, &p.areas[i], 0)) return; // already waiting
    if (p.count < std::size(p.areas)) p.areas[p.count++] = area;
    else lv_obj_invalidate_area(lv_screen_active(), &area);
}
} // namespace uipopup

// Draws the next strip of a popup that opens or closes; call it for every frame.
inline void ui_popup_tick()
{
    uipopup::Pending &p = uipopup::pending();
    if (p.count == 0) return;
    lv_area_t strip = p.areas[0];
    if (lv_area_get_height(&strip) > uipopup::kStripHeight) {
        strip.y2 = strip.y1 + uipopup::kStripHeight - 1;
        p.areas[0].y1 += uipopup::kStripHeight;
    } else {
        --p.count;
        for (uint8_t i = 0; i < p.count; ++i) p.areas[i] = p.areas[i + 1];
    }
    lv_obj_invalidate_area(lv_screen_active(), &strip);
}

// Without the redraw of its whole area that deleting an object asks for.
inline void ui_popup_close(lv_obj_t *box)
{
    lv_area_t area;
    lv_obj_get_coords(box, &area);
    lv_display_enable_invalidation(nullptr, false);
    lv_obj_delete(box);
    lv_display_enable_invalidation(nullptr, true);
    uipopup::redraw(area);
}

namespace uipopup {
inline void close_later(void *box) { ui_popup_close(static_cast<lv_obj_t *>(box)); }
} // namespace uipopup

// For handlers that run on a widget inside the box.
inline void ui_popup_close_async(lv_obj_t *box) { lv_async_call(uipopup::close_later, box); }

inline lv_obj_t *ui_popup(const char *title, bool close_button = false)
{
    lv_display_enable_invalidation(nullptr, false); // until ui_popup_show()
    lv_obj_t *box = lv_msgbox_create(lv_layer_top());
    lv_obj_set_style_text_font(lv_msgbox_add_title(box, title), &lv_font_montserrat_18, 0);
    if (close_button) {
        lv_obj_t *close = lv_msgbox_add_header_button(box, LV_SYMBOL_CLOSE);
        lv_obj_set_size(close, 72, 40);
        lv_obj_add_event_cb(close, [](lv_event_t *e) {
            ui_popup_close(static_cast<lv_obj_t *>(lv_event_get_user_data(e)));
        }, LV_EVENT_CLICKED, box);
    }
    lv_obj_add_event_cb(box, [](lv_event_t *e) {
        lv_async_call_cancel(uipopup::close_later, lv_event_get_target(e));
    }, LV_EVENT_DELETE, nullptr);
    lv_obj_set_ext_click_area(box, std::max(lv_display_get_horizontal_resolution(nullptr),
                                            lv_display_get_vertical_resolution(nullptr)));
    lv_obj_add_event_cb(box, [](lv_event_t *e) {
        lv_obj_t *popup = lv_event_get_target_obj(e);
        lv_indev_t *finger = lv_indev_active();
        if (finger == nullptr || popup != lv_event_get_current_target(e)) return;
        lv_point_t point;
        lv_area_t area;
        lv_indev_get_point(finger, &point);
        lv_obj_get_coords(popup, &area);
        if (!lv_area_is_point_on(&area, &point, 0)) ui_popup_close(popup);
    }, LV_EVENT_CLICKED, nullptr);
    return box;
}

// The box is complete: lay it out and start drawing it.
inline void ui_popup_show(lv_obj_t *box)
{
    lv_obj_update_layout(box);
    lv_display_enable_invalidation(nullptr, true);
    lv_area_t area;
    lv_obj_get_coords(box, &area);
    uipopup::redraw(area);
}

// While one lives, changes are not drawn; afterwards the area of `target` is, in strips like a
// popup. For changes that touch a large part of the screen at once.
struct UiStripRedraw {
    lv_obj_t *target;
    explicit UiStripRedraw(lv_obj_t *obj) : target(obj) { lv_display_enable_invalidation(nullptr, false); }
    UiStripRedraw(const UiStripRedraw &) = delete;
    ~UiStripRedraw()
    {
        lv_obj_update_layout(target);
        lv_display_enable_invalidation(nullptr, true);
        if (lv_obj_get_screen(target) != lv_screen_active()) return; // drawn when its screen is loaded
        lv_area_t area;
        lv_obj_get_coords(target, &area);
        uipopup::redraw(area);
    }
};

// Switches to another screen. Like a popup it is drawn in strips, not at once.
inline void ui_screen_load(lv_obj_t *screen)
{
    lv_display_enable_invalidation(nullptr, false);
    lv_screen_load(screen);
    lv_obj_update_layout(screen);
    lv_display_enable_invalidation(nullptr, true);
    lv_area_t area;
    lv_obj_get_coords(screen, &area);
    uipopup::redraw(area);
}

// A cyan-on-black display box.
inline lv_obj_t *ui_lcd(lv_obj_t *parent)
{
    lv_obj_t *lcd = ui_box(parent);
    lv_obj_set_style_bg_color(lcd, UI_C_LCD_BG, 0);
    lv_obj_set_style_bg_opa(lcd, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(lcd, UI_C_LCD_LINE, 0);
    lv_obj_set_style_border_width(lcd, 1, 0);
    lv_obj_set_style_radius(lcd, 4, 0);
    lv_obj_set_style_pad_hor(lcd, 8, 0);
    lv_obj_set_style_text_color(lcd, UI_C_LCD, 0);
    return lcd;
}
