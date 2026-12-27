#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include <utility>

#include "esp_attr.h"
#include "lvgl.h"
#include "touch_ui.hpp"
#include "touch_ui_widgets.hpp"
#include "WidgetViewCard.h"
#include "NoteSurfaceView.h"
#include "features/synth/KnobActivity.h"

// The controls of one preset page as touch-editable cards inside the main window.
// A touch sends the same paramUpdate a browser drag sends (ui_send_control_param), so
// routes, MIDI-CC-out and the activity display behave exactly like any other live change.
class PageControlsView
{
    struct Card
    {
        UiPageControl control;
        lv_obj_t *root;
        lv_obj_t *bar;    // Knob as a bar
        lv_obj_t *fader;  // Knob as a fader
        lv_obj_t *button; // Button; Up/Down: the up button
        lv_obj_t *down;   // Up/Down: the down button
        lv_obj_t *meter;  // VU meter
        UiWidgetViewCard *view; // sequencer or envelope, owned by its LVGL object
        lv_obj_t *value;     // labels can be missing in a page layout
        lv_obj_t *nodeValue;
        lv_color_t color; // Fader: groove fill
        uint8_t shownRaw = 0; // Fader: drawn position
        uint8_t lit = 0, peak = 0; // VU meter: lit segments, held segment (1-based)
        uint32_t peakTick = 0;
        bool dirty = false;
        int32_t x = 0, y = 0, h = 0;  // place on the page, for the reading order
        lv_obj_t *tag = nullptr;      // "P1": the panel element that moves it, or an arrow (see updateTag())
        uint8_t element = 0;          // automatically assigned, 0 = none
        int8_t pickup = 0;            // KnobActivity::pickup
        uint32_t pickupTick = 0;
    };
    struct Nav
    {
        PageControlsView *view;
        char target[sizeof(UiLayoutItem::target)];
    };
    lv_obj_t *panel_ = nullptr;
    std::vector<Card> cards_;
    std::vector<Nav> navs_;
    struct CachedView {
        char pageId[32];
        lv_obj_t *panel;
        std::vector<Card> cards;
        std::vector<Nav> navs;
    };
    std::vector<CachedView> cached_;
    char pageId_[32] = {};
    static constexpr size_t kCachedViews = 8;
    static constexpr uint32_t kMeterMs = 66; // every redraw disturbs the audio
    static constexpr uint32_t kPeakHoldMs = 1500;
    uint32_t meterTick_ = 0;
    lv_obj_t *zoomBox_ = nullptr;        // popup with the large view of an envelope
    UiWidgetViewCard *zoom_ = nullptr;   // in zoomBox_
    uint8_t zoomSlot_ = 0;
    panel::Assignment assigned_;
    uint32_t assignedSequence_ = 0;
    bool pageSent_ = true; // the first page can be drawn before the engine runs
    static constexpr uint32_t kPickupMs = 1500;

    void closeZoom()
    {
        if (zoomBox_ != nullptr) ui_popup_close(zoomBox_);
    }

    void saveCurrent()
    {
        if (panel_ == nullptr) return;
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        if (cached_.size() >= kCachedViews) {
            lv_obj_delete(cached_.front().panel);
            cached_.erase(cached_.begin());
        }
        CachedView saved{};
        snprintf(saved.pageId, sizeof(saved.pageId), "%s", pageId_);
        saved.panel = panel_;
        saved.cards = std::move(cards_); // Event user-data pointers stay at the same addresses.
        saved.navs = std::move(navs_);
        cards_.clear();
        navs_.clear();
        cached_.push_back(std::move(saved));
        panel_ = nullptr;
        pageId_[0] = '\0';
    }

    static void setText(lv_obj_t *label, const char *text)
    {
        if (label != nullptr && strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
    }

    static void takeState(Card &card, const KnobActivity &activity)
    {
        if (card.control.kind == UI_CONTROL_UPDOWN) card.control.list_index = activity.raw;
        // While a finger is on the button, the touch is the newest state.
        if (card.control.kind != UI_CONTROL_BUTTON || lv_obj_has_state(card.button, LV_STATE_PRESSED)) return;
        card.control.was_above = activity.on;
        card.control.list_index = activity.listIndex;
    }

    // Tells the engine whose content this page shows.
    void watch()
    {
        const char *ids[WidgetView::kMaxWatched];
        uint8_t count = 0;
        for (const auto &card : cards_)
            if (card.view != nullptr && count < WidgetView::kMaxWatched) ids[count++] = card.control.widget_id;
        ui_watch_widgets(ids, count);

        // The same for the panel: its elements move these controls, unless they were learned for others.
        EXT_RAM_BSS_ATTR static panel::Page page; // LVGL task only; too large for its stack
        page = panel::Page();
        std::vector<panel::Placed> placed;
        for (size_t i = 0; i < cards_.size(); ++i)
            if (cards_[i].control.kind == UI_CONTROL_KNOB || cards_[i].control.kind == UI_CONTROL_BUTTON)
                placed.push_back({cards_[i].x, cards_[i].y, cards_[i].h, static_cast<int>(i)});
        panel::sortReadingOrder(placed.data(), static_cast<int>(placed.size()));
        for (const auto &place : placed)
        {
            const UiPageControl &control = cards_[place.item].control;
            page.add(control.widget_id, panelIndex(control), control.kind == UI_CONTROL_BUTTON);
        }
        pageSent_ = ui_panel_page(&page);
        updateTags();
    }

    // Position within its layer, as in WidgetSlot::panel.
    static uint8_t panelIndex(const UiPageControl &control) { return control.control_index % 16; }

    static void updateTag(Card &card)
    {
        char text[16] = "";
        const char *arrow = card.pickup > 0 ? LV_SYMBOL_UP : card.pickup < 0 ? LV_SYMBOL_DOWN : "";
        if (card.element != 0) snprintf(text, sizeof(text), "P%u%s%s", card.element, arrow[0] != '\0' ? " " : "", arrow);
        else snprintf(text, sizeof(text), "%s", arrow);
        if (card.tag == nullptr)
        {
            if (text[0] == '\0') return;
            card.tag = lv_label_create(card.root);
            lv_obj_add_flag(card.tag, LV_OBJ_FLAG_IGNORE_LAYOUT);
            lv_obj_set_style_text_font(card.tag, ui_font(12), 0);
            lv_obj_set_style_text_color(card.tag, UI_C_ACCENT, 0);
            lv_obj_set_style_bg_color(card.tag, lv_color_black(), 0); // the bar of a slider has the same color as the text
            lv_obj_set_style_bg_opa(card.tag, LV_OPA_COVER, 0);
            lv_obj_set_style_pad_hor(card.tag, 2, 0);
            lv_obj_align(card.tag, LV_ALIGN_TOP_LEFT, 2, 0);
        }
        setText(card.tag, text);
    }

    void updateTags()
    {
        for (auto &card : cards_)
        {
            const uint8_t kind = card.control.kind;
            if (kind != UI_CONTROL_KNOB && kind != UI_CONTROL_BUTTON) continue;
            const auto &targets = kind == UI_CONTROL_KNOB ? assigned_.turn : assigned_.press;
            uint8_t element = 0;
            for (uint8_t i = 0; i < panel::kElements && element == 0; ++i)
                if (targets[i].index == panelIndex(card.control) && strcmp(targets[i].widget, card.control.widget_id) == 0)
                    element = static_cast<uint8_t>(i + 1);
            if (card.element == element) continue;
            card.element = element;
            updateTag(card);
        }
    }

    static void refresh(Card &card)
    {
        card.dirty = false;
        char text[24];
        if (card.control.kind >= UI_CONTROL_VU) return; // see tick()
        if (card.control.kind != UI_CONTROL_KNOB)
        {
            snprintf(text, sizeof(text), "%.4g", static_cast<double>(card.control.value));
            setText(card.value, text);
            if (card.control.kind == UI_CONTROL_BUTTON)
            {
                // Same rule as updateButtonVisual() in main.js.
                if (card.control.list_count >= 2 ? card.control.list_index > 0 : card.control.was_above) lv_obj_add_state(card.button, LV_STATE_CHECKED);
                else lv_obj_remove_state(card.button, LV_STATE_CHECKED);
            }
            return;
        }
        if (card.fader != nullptr)
        {
            if (card.shownRaw != card.control.raw)
            {
                const lv_area_t moved = UiFader(card.fader).capArea(std::min(card.shownRaw, card.control.raw),
                                                                    std::max(card.shownRaw, card.control.raw));
                card.shownRaw = card.control.raw;
                lv_obj_invalidate_area(card.fader, &moved);
            }
        }
        else if (lv_bar_get_value(card.bar) != card.control.raw)
            lv_bar_set_value(card.bar, card.control.raw, LV_ANIM_OFF);
        snprintf(text, sizeof(text), "%u", static_cast<unsigned>(card.control.raw));
        setText(card.value, text);
        snprintf(text, sizeof(text), "%.2f", static_cast<double>(card.control.value));
        setText(card.nodeValue, text);
    }

    static void updateMeter(Card &card, uint32_t now)
    {
        const UiVuMeter meter(card.meter);
        const float level = ui_vu_level(card.control.widget_id) / card.control.max;
        const float db = level > 0.0f ? 20.0f * log10f(level) : -UiVuMeter::kRangeDb;
        const int32_t lit = std::clamp<int32_t>(
            lroundf((db / UiVuMeter::kRangeDb + 1.0f) * static_cast<float>(meter.segments)), 0, meter.segments);
        const auto redraw = [&](int32_t first, int32_t last) {
            const lv_area_t area = meter.area(first, last);
            lv_obj_invalidate_area(card.meter, &area);
        };
        if (lit != card.lit) redraw(std::min<int32_t>(lit, card.lit), std::max<int32_t>(lit, card.lit) - 1);
        card.lit = static_cast<uint8_t>(lit);
        int32_t peak = card.peak;
        if (lit >= peak)
        {
            peak = lit;
            card.peakTick = now;
        }
        else if (now - card.peakTick >= kPeakHoldMs) peak = lit;
        if (peak == card.peak) return;
        for (const int32_t segment : {static_cast<int32_t>(card.peak), peak})
            if (segment > lit) redraw(segment - 1, segment - 1); // the others are lit anyway
        card.peak = static_cast<uint8_t>(peak);
    }

    static void onDraw(lv_event_t *e)
    {
        const Card &card = *static_cast<const Card *>(lv_event_get_user_data(e));
        lv_layer_t *layer = lv_event_get_layer(e);
        if (card.meter != nullptr) UiVuMeter(card.meter).draw(layer, card.lit, card.peak);
        else UiFader(card.fader).draw(layer, card.shownRaw, card.color);
    }

    // One step per tap, repeated while held. Same limits as the engine's UpDownButton: no wraparound.
    static void onStep(lv_event_t *e)
    {
        Card &card = *static_cast<Card *>(lv_event_get_user_data(e));
        UiPageControl &c = card.control;
        const int direction = lv_event_get_current_target(e) == card.button ? 1 : -1;
        if (lv_event_get_code(e) == LV_EVENT_PRESSED) lv_indev_set_long_press_repeat_time(lv_indev_active(), 150);
        if (c.list_count >= 2)
        {
            const int index = std::clamp(c.list_index + direction, 0, c.list_count - 1);
            if (index == c.list_index) return;
            c.list_index = static_cast<uint8_t>(index);
            ui_send_control_param(c.widget_id, c.kind, 0, "listIndex", static_cast<float>(index));
            return; // the engine reports the value of the new list entry
        }
        const float value = std::max(c.min, std::min(c.max, c.value + static_cast<float>(direction) * c.step));
        if (value == c.value) return;
        c.value = value;
        ui_send_control_param(c.widget_id, c.kind, 0, "currentValue", value);
        refresh(card);
    }

    // Finger position on the bar or fader sets the raw value (0..127), same paramUpdate as a browser drag.
    static void onBarTouch(lv_event_t *e)
    {
        Card &card = *static_cast<Card *>(lv_event_get_user_data(e));
        lv_point_t point;
        lv_indev_get_point(lv_indev_get_act(), &point);
        int32_t raw;
        if (card.fader != nullptr) raw = UiFader(card.fader).raw(point);
        else
        {
            lv_area_t area;
            lv_obj_get_coords(card.bar, &area);
            const int32_t width = lv_area_get_width(&area);
            const int32_t height = lv_area_get_height(&area);
            // Same rule as lv_bar's automatic orientation.
            raw = width >= height ? (point.x - area.x1) * 127 / std::max<int32_t>(width - 1, 1)
                                  : (area.y2 - point.y) * 127 / std::max<int32_t>(height - 1, 1);
            raw = std::clamp<int32_t>(raw, 0, 127);
        }
        if (raw == card.control.raw) return;
        card.control.raw = static_cast<uint8_t>(raw);
        ui_send_control_param(card.control.widget_id, card.control.kind, card.control.control_index, "raw", static_cast<float>(raw));
        refresh(card);
    }

    // Mirrors Graph::handleMidiEvent's button press/release handling.
    static void onButton(lv_event_t *e)
    {
        Card &card = *static_cast<Card *>(lv_event_get_user_data(e));
        UiPageControl &c = card.control;
        const bool pressed = lv_event_get_code(e) == LV_EVENT_PRESSED;
        if (c.switch_mode)
        {
            if (!pressed) return;
            if (c.list_count >= 2)
            {
                c.list_index = static_cast<uint8_t>((c.list_index + 1) % c.list_count);
                ui_send_control_param(c.widget_id, c.kind, c.control_index, "listIndex", c.list_index);
            }
            else
            {
                c.was_above = !c.was_above;
                ui_send_control_param(c.widget_id, c.kind, c.control_index, "wasAbove", c.was_above ? 1.0f : 0.0f);
            }
        }
        else
        {
            if (pressed && c.list_count >= 2 && !c.was_above)
            {
                c.list_index = static_cast<uint8_t>((c.list_index + 1) % c.list_count);
                ui_send_control_param(c.widget_id, c.kind, c.control_index, "listIndex", c.list_index);
            }
            c.was_above = pressed;
            ui_send_control_param(c.widget_id, c.kind, c.control_index, "wasAbove", pressed ? 1.0f : 0.0f);
        }
        refresh(card);
    }

    // Stores a card whose widgets exist and connects its touch events. cards_ must have been
    // reserved: the card addresses are event user data.
    void addCard(const Card &card)
    {
        cards_.push_back(card);
        Card &stored = cards_.back();
        if (stored.fader != nullptr || stored.meter != nullptr)
            lv_obj_add_event_cb(stored.fader != nullptr ? stored.fader : stored.meter, onDraw, LV_EVENT_DRAW_MAIN, &stored);
        if (stored.control.kind == UI_CONTROL_UPDOWN)
        {
            for (lv_obj_t *button : {stored.button, stored.down})
                for (const lv_event_code_t code : {LV_EVENT_PRESSED, LV_EVENT_LONG_PRESSED, LV_EVENT_LONG_PRESSED_REPEAT})
                    lv_obj_add_event_cb(button, onStep, code, &stored);
        }
        else if (stored.control.kind == UI_CONTROL_BUTTON)
        {
            lv_obj_add_event_cb(stored.button, onButton, LV_EVENT_PRESSED, &stored);
            lv_obj_add_event_cb(stored.button, onButton, LV_EVENT_RELEASED, &stored);
            lv_obj_add_event_cb(stored.button, onButton, LV_EVENT_PRESS_LOST, &stored);
        }
        else if (stored.control.kind == UI_CONTROL_KNOB)
        {
            lv_obj_t *control = stored.fader != nullptr ? stored.fader : stored.bar;
            stored.shownRaw = stored.control.raw;
            lv_obj_add_flag(control, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(control, onBarTouch, LV_EVENT_PRESSED, &stored);
            lv_obj_add_event_cb(control, onBarTouch, LV_EVENT_PRESSING, &stored);
        }
        refresh(stored);
    }

    // The page as drawn in the web editor. Its preview (lcd-layout-editor.js) uses the same
    // measures as ui_layout_card().
    void buildLayout(const UiPageControls &controls)
    {
        cards_.reserve(controls.item_count);
        navs_.reserve(controls.item_count);
        for (uint16_t i = 0; i < controls.item_count; ++i)
        {
            const UiLayoutItem &item = controls.items[i];
            const lv_font_t *font = ui_font(item.font);
            const bool text_color = item.text_color != UI_LAYOUT_COLOR_DEFAULT;
            if (item.kind == UI_LAYOUT_CONTROL)
            {
                Card card{};
                card.control = controls.controls[item.control];
                const uint8_t kind = card.control.kind;
                const UiLayoutCard widget = ui_layout_card(panel_, kind, item);
                card.root = widget.root;
                if (kind >= UI_CONTROL_GRID) card.view = UiWidgetViewCard::create(widget.control, card.control, item);
                else (kind == UI_CONTROL_VU     ? card.meter
                      : kind != UI_CONTROL_KNOB ? card.button
                      : item.fader              ? card.fader
                                                : card.bar) = widget.control;
                card.down = widget.down;
                card.color = item.color != UI_LAYOUT_COLOR_DEFAULT ? lv_color_hex(item.color) : UI_C_ACCENT;
                card.value = widget.value;
                card.nodeValue = widget.nodeValue;
                if (widget.name != nullptr) lv_label_set_text(widget.name, card.control.name);
                if (item.color != UI_LAYOUT_COLOR_DEFAULT)
                {
                    const lv_color_t color = lv_color_hex(item.color);
                    if (card.bar != nullptr) ui_bar_color(card.bar, color);
                    for (lv_obj_t *button : {card.button, card.down})
                        if (button != nullptr) ui_button_color(button, color);
                }
                if (text_color)
                    for (lv_obj_t *label : {widget.value, widget.nodeValue, widget.name, card.down != nullptr ? card.button : nullptr, card.down})
                        if (label != nullptr) lv_obj_set_style_text_color(label, lv_color_hex(item.text_color), 0);
                lv_obj_set_pos(widget.root, item.x, item.y);
                card.x = item.x;
                card.y = item.y;
                card.h = item.h;
                addCard(card);
            }
            else if (item.kind == UI_LAYOUT_BOX)
            {
                lv_obj_t *box = ui_box(panel_);
                lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE); // touches reach the control below
                lv_obj_set_pos(box, item.x, item.y);
                lv_obj_set_size(box, item.w, item.h);
                lv_obj_set_style_radius(box, item.radius, 0);
                lv_obj_set_style_bg_color(box, item.color != UI_LAYOUT_COLOR_DEFAULT ? lv_color_hex(item.color) : UI_C_CARD, 0);
                lv_obj_set_style_bg_opa(box, item.background ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_color(box, text_color ? lv_color_hex(item.text_color) : UI_C_LINE, 0);
                lv_obj_set_style_border_width(box, item.border, 0);
            }
            else if (item.kind == UI_LAYOUT_NOTES)
            {
                lv_obj_t *notes = ui_box(panel_);
                lv_obj_set_pos(notes, item.x, item.y);
                lv_obj_set_size(notes, item.w, item.h);
                const UiLayoutNotes &source = controls.notes[item.control];
                NoteSurfaceView::create(notes, source.surface, {item.color, item.text_color, font}, source.names);
            }
            else if (item.kind == UI_LAYOUT_LABEL)
            {
                constexpr lv_text_align_t kAlign[] = {LV_TEXT_ALIGN_LEFT, LV_TEXT_ALIGN_CENTER, LV_TEXT_ALIGN_RIGHT};
                lv_obj_t *label = ui_line(panel_, font, item.w, kAlign[item.align]);
                lv_label_set_text(label, item.text);
                lv_obj_set_pos(label, item.x, item.y + (item.h - lv_font_get_line_height(font)) / 2);
                if (text_color) lv_obj_set_style_text_color(label, lv_color_hex(item.text_color), 0);
            }
            else
            {
                Nav nav{};
                nav.view = this;
                snprintf(nav.target, sizeof(nav.target), "%s", item.target);
                navs_.push_back(nav);
                lv_obj_t *button = ui_button(panel_, item.text, font);
                lv_obj_set_pos(button, item.x, item.y);
                lv_obj_set_size(button, item.w, item.h);
                lv_obj_set_style_pad_all(button, 0, 0);
                if (item.color != UI_LAYOUT_COLOR_DEFAULT) ui_button_color(button, lv_color_hex(item.color));
                if (text_color) lv_obj_set_style_text_color(button, lv_color_hex(item.text_color), 0);
                lv_obj_add_event_cb(button, [](lv_event_t *e) {
                    const Nav &target = *static_cast<Nav *>(lv_event_get_user_data(e));
                    if (target.view->onNavigate != nullptr) target.view->onNavigate(target.target);
                }, LV_EVENT_CLICKED, &navs_.back());
            }
        }
    }

    // Creates the view of a page as the current one, still hidden: building it redraws nothing.
    void build(lv_obj_t *parent, const UiPageControls &controls, const char *pageId)
    {
        snprintf(pageId_, sizeof(pageId_), "%s", pageId);
        panel_ = ui_box(parent);
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        if (controls.has_layout)
        {
            lv_obj_set_size(panel_, LV_PCT(100), LV_PCT(100));
            buildLayout(controls);
            return;
        }
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_style(panel_, &uitheme::styles().scroll, LV_PART_SCROLLBAR);
        lv_obj_set_size(panel_, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_pad_all(panel_, 8, 0);
        lv_obj_set_style_pad_row(panel_, 12, 0);
        lv_obj_set_style_pad_column(panel_, 12, 0);
        lv_obj_set_flex_flow(panel_, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_scroll_dir(panel_, LV_DIR_VER);

        // Card addresses are event user data: reserve up front so push_back never moves them.
        cards_.reserve(controls.count);
        for (uint16_t i = 0; i < controls.count; ++i)
        {
            Card card{};
            card.x = i; // rows of cards: already in reading order
            card.control = controls.controls[i];
            if (card.control.kind == UI_CONTROL_VU) continue; // only where a layout places it
            if (card.control.kind == UI_CONTROL_UPDOWN)
            {
                UiLayoutItem item{};
                item.w = kUiCardWidth;
                item.h = kUiCardHeight;
                item.font = 16;
                item.value_font = 24;
                item.show_value = true;
                const UiLayoutCard widget = ui_layout_card(panel_, UI_CONTROL_UPDOWN, item);
                card.root = widget.root;
                card.button = widget.control;
                card.down = widget.down;
                card.value = widget.value;
                lv_label_set_text(widget.name, card.control.name);
                addCard(card);
                continue;
            }
            lv_obj_t *device;
            lv_obj_t *port;
            lv_obj_t *name;
            if (card.control.kind == UI_CONTROL_BUTTON)
            {
                const UiButtonCard widget = ui_button_card(panel_);
                card.root = widget.root;
                card.button = widget.button;
                card.value = widget.value;
                card.nodeValue = widget.nodeValue;
                device = widget.device;
                port = widget.port;
                name = widget.name;
            }
            else
            {
                const UiKnobCard widget = ui_knob_card(panel_);
                card.root = widget.root;
                card.bar = widget.bar;
                card.value = widget.value;
                card.nodeValue = widget.nodeValue;
                device = widget.device;
                port = widget.port;
                name = widget.name;
            }
            lv_label_set_text(name, card.control.name);
            lv_label_set_text(device, card.control.widget_label);
            lv_label_set_text(port, "");
            lv_label_set_text(card.nodeValue, "");
            addCard(card);
        }
    }

public:
    void (*onNavigate)(const char *pageId) = nullptr; // a navigation button was tapped

    // Shows an envelope of the open page as a popup, almost as large as the display.
    void openZoom(const UiWidgetViewCard &source)
    {
        if (zoomBox_ != nullptr || source.zoomed()) return;
        uint8_t slot = 0; // counted as in tick()
        for (const auto &card : cards_) {
            if (card.view == &source) break;
            if (card.view != nullptr) ++slot;
        }
        lv_obj_t *box = ui_popup(source.name(), true);
        zoomBox_ = box;
        zoomSlot_ = slot;
        lv_obj_add_event_cb(box, [](lv_event_t *e) {
            auto &view = *static_cast<PageControlsView *>(lv_event_get_user_data(e));
            view.zoomBox_ = nullptr;
            view.zoom_ = nullptr;
        }, LV_EVENT_DELETE, this);
        lv_obj_set_size(box, lv_display_get_horizontal_resolution(nullptr) - 24, lv_display_get_vertical_resolution(nullptr) - 24);
        lv_obj_t *content = lv_msgbox_get_content(box);
        lv_obj_set_flex_grow(content, 1);
        lv_obj_set_style_pad_all(content, 8, 0);
        lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *curve = ui_box(content);
        lv_obj_set_size(curve, LV_PCT(100), LV_PCT(100));
        zoom_ = UiWidgetViewCard::createZoomed(curve, source);
        ui_popup_show(box);
    }

    void clear()
    {
        closeZoom();
        if (panel_ != nullptr) lv_obj_delete(panel_);
        panel_ = nullptr;
        cards_.clear();
        navs_.clear();
        for (auto &view : cached_) lv_obj_delete(view.panel);
        cached_.clear();
        pageId_[0] = '\0';
        watch();
    }

    void show(lv_obj_t *parent, const UiPageControls &controls, const char *pageId = "")
    {
        closeZoom();
        if (pageId[0] != '\0') {
            if (panel_ != nullptr && strcmp(pageId_, pageId) == 0) {
                setHidden(false);
                tick();
                return;
            }
            saveCurrent();
            for (auto it = cached_.begin(); it != cached_.end(); ++it) {
                if (strcmp(it->pageId, pageId) != 0) continue;
                panel_ = it->panel;
                cards_ = std::move(it->cards);
                navs_ = std::move(it->navs);
                cached_.erase(it);
                snprintf(pageId_, sizeof(pageId_), "%s", pageId);
                watch();
                setHidden(false);
                tick();
                return;
            }
        } else clear();
        build(parent, controls, pageId);
        watch();
        setHidden(false);
    }

    // Build a hidden view during prefetch, keeping the visible page unchanged.
    void prepare(lv_obj_t *parent, const UiPageControls &controls, const char *pageId)
    {
        if (strcmp(pageId_, pageId) == 0 || cached_.size() >= kCachedViews - 1) return;
        for (const auto &view : cached_)
            if (strcmp(view.pageId, pageId) == 0) return;
        // The current view is only set aside, not hidden: every redraw of it disturbs the audio.
        CachedView current{};
        snprintf(current.pageId, sizeof(current.pageId), "%s", pageId_);
        current.panel = std::exchange(panel_, nullptr);
        current.cards = std::move(cards_);
        current.navs = std::move(navs_);
        cards_.clear();
        navs_.clear();
        build(parent, controls, pageId);
        saveCurrent();
        snprintf(pageId_, sizeof(pageId_), "%s", current.pageId);
        panel_ = current.panel;
        cards_ = std::move(current.cards);
        navs_ = std::move(current.navs);
    }

    // The open page shows this envelope: no activity card needed.
    bool showsEnvelope(const char *widgetId) const
    {
        return panel_ != nullptr && !lv_obj_has_flag(panel_, LV_OBJ_FLAG_HIDDEN) &&
               std::any_of(cards_.begin(), cards_.end(), [widgetId](const Card &card) {
                   return card.control.kind == UI_CONTROL_ENVELOPE && strcmp(card.control.widget_id, widgetId) == 0;
               });
    }

    // Gives a panel element to the control under a finger. Returns what the user should know, nullptr = done.
    const char *learnPanel(const lv_point_t &point, int element, bool turns, bool presses, bool pot)
    {
        for (auto &card : cards_)
        {
            const uint8_t kind = card.control.kind;
            lv_area_t area;
            lv_obj_get_coords(card.root, &area);
            if (kind > UI_CONTROL_UPDOWN || point.x < area.x1 || point.x > area.x2 || point.y < area.y1 || point.y > area.y2) continue;
            uint8_t index = kind == UI_CONTROL_UPDOWN ? 0 : panelIndex(card.control);
            if (kind == UI_CONTROL_KNOB && !turns) return "A button cannot move this. Tap another control.";
            if (kind == UI_CONTROL_BUTTON && !presses) return "This needs a push button. Tap another control.";
            if (kind == UI_CONTROL_UPDOWN && pot) return "A pot cannot move this. Tap another control.";
            if (kind == UI_CONTROL_UPDOWN && !turns)
            {
                lv_obj_get_coords(card.button, &area);
                index = point.x >= area.x1 && point.x <= area.x2 && point.y >= area.y1 && point.y <= area.y2 ? 1 : 2;
            }
            ui_panel_learn(card.control.widget_id, index, element);
            return nullptr;
        }
        return "Tap a knob, a slider or a button.";
    }

    void setHidden(bool hidden)
    {
        if (panel_ == nullptr) return;
        if (hidden) lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    }

    // Takes over a value change from MIDI, the browser or this view's own touches.
    // Returns true when the control is on this page (so the activity overlay can stay away).
    bool apply(const KnobActivity &activity, bool defer = false)
    {
        bool shown = false;
        for (auto &card : cards_)
        {
            if (card.control.control_index != activity.controlIndex ||
                strcmp(card.control.widget_id, activity.sourceId) != 0)
                continue;
            shown = true;
            if (activity.pickup != 0 || card.pickup != 0)
            {
                card.pickupTick = lv_tick_get();
                if (card.pickup != activity.pickup)
                {
                    card.pickup = activity.pickup;
                    updateTag(card);
                }
            }
            // While a finger is on the bar, the touch is the newest value - don't jump back.
            if (card.control.kind != UI_CONTROL_KNOB) takeState(card, activity);
            else if (!lv_obj_has_state(card.fader != nullptr ? card.fader : card.bar, LV_STATE_PRESSED))
                card.control.raw = activity.raw;
            card.control.value = activity.sourceValue;
            if (defer) card.dirty = true;
            else refresh(card);
        }
        // Hidden cached pages track live state without formatting or invalidating pixels.
        for (auto &view : cached_)
            for (auto &card : view.cards)
                if (card.control.control_index == activity.controlIndex &&
                    strcmp(card.control.widget_id, activity.sourceId) == 0) {
                    if (card.control.kind == UI_CONTROL_KNOB) card.control.raw = activity.raw;
                    else takeState(card, activity);
                    card.control.value = activity.sourceValue;
                    card.dirty = true;
                }
        return shown;
    }

    void tick()
    {
        for (auto &card : cards_)
            if (card.dirty) refresh(card);
        const uint32_t now = lv_tick_get();
        if (panel_ == nullptr || lv_obj_has_flag(panel_, LV_OBJ_FLAG_HIDDEN)) return;
        if (!pageSent_) watch();
        if (ui_panel_assignment(&assigned_, &assignedSequence_)) updateTags();
        for (auto &card : cards_)
        {
            if (card.pickup == 0 || now - card.pickupTick < kPickupMs) continue;
            card.pickup = 0;
            updateTag(card);
        }
        if (zoomBox_ != nullptr) { // it covers the page: spare the audio the redraws below
            if (zoom_ != nullptr) zoom_->update(zoomSlot_, now);
            return;
        }
        uint8_t slot = 0;
        for (auto &card : cards_)
            if (card.view != nullptr && slot < WidgetView::kMaxWatched) card.view->update(slot++, now);
        if (now - meterTick_ < kMeterMs) return;
        meterTick_ = now;
        for (auto &card : cards_)
            if (card.meter != nullptr) updateMeter(card, now);
    }
};
