#pragma once

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <new>
#include <vector>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "NotePlayer.h"
#include "touch_ui.hpp"
#include "touch_ui_widgets.hpp"

// The one NotePlayer, shared by the touch task (feeds it) and the LVGL task (tells it what is on
// the display and lights the keys).
class NoteInput
{
    SemaphoreHandle_t mutex_ = xSemaphoreCreateMutex();
    NotePlayer player_{ui_send_midi};

public:
    std::atomic<bool> playable{false};

    static NoteInput &get()
    {
        static NoteInput input;
        return input;
    }
    template <typename F> auto locked(F use)
    {
        struct Lock {
            SemaphoreHandle_t mutex;
            explicit Lock(SemaphoreHandle_t m) : mutex(m) { xSemaphoreTake(mutex, portMAX_DELAY); }
            ~Lock() { xSemaphoreGive(mutex); }
        } lock(mutex_);
        return use(player_);
    }
};

// A keyboard, pads or a pitch bend / modulation strip on the display: one LVGL object, drawn by
// hand, so that a played key only redraws the part that lights up. The preview in
// lcd-layout-editor.js (renderKeys, renderPads) uses the same measures.
class NoteSurfaceView
{
public:
    struct Look
    {
        uint32_t color = UI_LAYOUT_COLOR_DEFAULT; // lit keys; also the pads themselves
        uint32_t textColor = UI_LAYOUT_COLOR_DEFAULT;
        const lv_font_t *font = &lv_font_montserrat_16;
    };

private:
    lv_obj_t *obj_;
    NoteSurface surface_;
    Look look_;
    PadName names_[NoteSurface::kMaxPads] = {};
    uint64_t lit_ = 0;
    int slide_ = 0; // strips: drawn value
    bool editing_ = false;

    static std::vector<NoteSurfaceView *> &views()
    {
        static std::vector<NoteSurfaceView *> list;
        return list;
    }

    lv_area_t box() const
    {
        lv_area_t area;
        lv_obj_get_coords(obj_, &area);
        return area;
    }
    lv_area_t area(const NoteRect &r) const
    {
        const lv_area_t b = box();
        return {b.x1 + r.x1, b.y1 + r.y1, b.x1 + r.x2, b.y1 + r.y2};
    }
    // The part of a key that lights up. On a white key it is clear of the black ones.
    lv_area_t litArea(int key) const
    {
        lv_area_t a = area(surface_.key(key));
        if (surface_.kind == NoteSurface::Pads) return {a.x1 + 3, a.y1 + 3, a.x2 - 3, a.y2 - 3};
        if (NoteSurface::black(key)) a.y1 += lv_area_get_height(&a) / 2;
        else {
            a.y1 = box().y1 + surface_.h * 62 / 100 + 2;
            --a.x2;
        }
        return a;
    }
    lv_area_t labelArea(int key) const
    {
        lv_area_t a = litArea(key);
        const int32_t height = lv_font_get_line_height(look_.font);
        a.y1 = surface_.kind == NoteSurface::Pads ? (a.y1 + a.y2 + 1 - height) / 2 : a.y2 - height - 5;
        a.y2 = a.y1 + height - 1;
        return a;
    }
    lv_color_t litColor() const { return look_.color != UI_LAYOUT_COLOR_DEFAULT ? lv_color_hex(look_.color) : UI_C_ACCENT; }

    void text(lv_layer_t *layer, const char *string, const lv_area_t &where, lv_color_t color) const
    {
        const lv_font_t *font = look_.font;
        lv_area_t a = where;
        const auto wide = [&] {
            lv_point_t size;
            lv_text_get_size(&size, string, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            return size.x > lv_area_get_width(&a);
        };
        if (surface_.kind == NoteSurface::Keys && wide()) return; // the keys are too narrow
        if (surface_.kind == NoteSurface::Pads)
            for (size_t i = std::size(kUiFonts); i > 0 && wide(); --i) {
                if (lv_font_get_line_height(kUiFonts[i - 1].font) >= lv_font_get_line_height(font)) continue;
                font = kUiFonts[i - 1].font;
                a.y1 += (lv_area_get_height(&a) - lv_font_get_line_height(font)) / 2;
                a.y2 = a.y1 + lv_font_get_line_height(font) - 1;
            }
        lv_draw_label_dsc_t dsc;
        lv_draw_label_dsc_init(&dsc);
        dsc.text = string;
        dsc.text_local = 1;
        dsc.font = font;
        dsc.color = color;
        dsc.align = LV_TEXT_ALIGN_CENTER;
        dsc.flag = LV_TEXT_FLAG_EXPAND; // never a second line
        lv_draw_label(layer, &dsc, &a);
    }

    void drawKeys(lv_layer_t *layer) const
    {
        const int count = surface_.keyCount();
        ui_fill_rect(layer, box(), UI_C_GROOVE);
        for (const bool black : {false, true})
            for (int i = 0; i < count; ++i) {
                if (NoteSurface::black(i) != black) continue;
                lv_area_t a = area(surface_.key(i));
                if (!black) --a.x2;
                ui_fill_rect(layer, a, black ? lv_color_hex(0x15181c) : lv_color_hex(0xe2e4e8));
                if ((lit_ >> i) & 1) ui_fill_rect(layer, litArea(i), litColor());
                if (i % 12 != 0) continue;
                char name[8];
                noteName(surface_.note(i), name, sizeof(name));
                text(layer, name, labelArea(i), lv_color_hex(0x3a4049));
            }
    }

    void drawPads(lv_layer_t *layer) const
    {
        const bool colored = look_.color != UI_LAYOUT_COLOR_DEFAULT;
        const lv_color_t idle = colored ? lv_color_mix(litColor(), lv_color_black(), 110) : lv_color_hex(0x282c33);
        for (int i = 0; i < surface_.keyCount(); ++i) {
            const lv_area_t a = litArea(i);
            const lv_area_t &clip = layer->_clip_area;
            if (a.x2 < clip.x1 || a.x1 > clip.x2 || a.y2 < clip.y1 || a.y1 > clip.y2) continue;
            const bool lit = (lit_ >> i) & 1;
            ui_fill_rect(layer, a, editing_ ? UI_C_ACCENT : lv_color_hex(0x434a55), 6);
            const int edge = editing_ ? 2 : 1;
            ui_fill_rect(layer, {a.x1 + edge, a.y1 + edge, a.x2 - edge, a.y2 - edge}, lit ? litColor() : idle, 5);
            char name[8];
            noteName(surface_.note(i), name, sizeof(name));
            text(layer, names_[i][0] != '\0' ? names_[i] : name, labelArea(i),
                 lit                                             ? lv_color_black()
                 : look_.textColor != UI_LAYOUT_COLOR_DEFAULT ? lv_color_hex(look_.textColor)
                                                              : UI_C_TEXT);
        }
    }

    // ---- Strips ----
    static constexpr int32_t kCap = 14;
    int32_t capY(int value) const
    {
        const lv_area_t b = box();
        const int32_t travel = lv_area_get_height(&b) - kCap - 4;
        const int32_t up = surface_.kind == NoteSurface::Bend ? (value + 8192) * travel / 16383 : value * travel / 127;
        return b.y2 - 2 - kCap + 1 - up;
    }
    void drawStrip(lv_layer_t *layer) const
    {
        const lv_area_t b = box();
        const bool bend = surface_.kind == NoteSurface::Bend;
        ui_fill_rect(layer, b, UI_C_LINE, 4);
        ui_fill_rect(layer, {b.x1 + 1, b.y1 + 1, b.x2 - 1, b.y2 - 1}, UI_C_GROOVE, 3);
        const int32_t y = capY(slide_), from = capY(0) + kCap / 2;
        ui_fill_rect(layer, {b.x1 + 4, std::min(from, y + kCap / 2), b.x2 - 4, std::max(from, y + kCap / 2)},
                     lv_color_mix(litColor(), UI_C_GROOVE, 150));
        ui_fill_rect(layer, {b.x1 + 3, y, b.x2 - 3, y + kCap - 1}, UI_C_CAP, 2);
        const int32_t height = lv_font_get_line_height(look_.font);
        text(layer, bend ? "Bend" : "Mod", {b.x1, b.y1 + 6, b.x2, b.y1 + 6 + height - 1}, UI_C_DIM);
    }
    void slideTo(int value)
    {
        if (value == slide_) return;
        const lv_area_t b = box();
        const int32_t before = capY(slide_), now = capY(value);
        slide_ = value;
        const lv_area_t moved = {b.x1, std::min(before, now), b.x2, std::max(before, now) + kCap};
        if (before != now) lv_obj_invalidate_area(obj_, &moved);
    }

    void light(uint64_t keys)
    {
        uint64_t changed = keys ^ lit_;
        lit_ = keys;
        for (int i = 0; changed != 0; ++i, changed >>= 1)
            if (changed & 1) {
                const lv_area_t a = litArea(i);
                lv_obj_invalidate_area(obj_, &a);
            }
    }

    static void onDraw(lv_event_t *e)
    {
        const auto &view = *static_cast<NoteSurfaceView *>(lv_event_get_user_data(e));
        lv_layer_t *layer = lv_event_get_layer(e);
        if (view.surface_.kind == NoteSurface::Keys) view.drawKeys(layer);
        else if (view.surface_.kind == NoteSurface::Pads) view.drawPads(layer);
        else view.drawStrip(layer);
    }

    NoteSurfaceView(lv_obj_t *obj, const NoteSurface &surface, const Look &look) : obj_(obj), surface_(surface), look_(look)
    {
        static uint8_t id = 0;
        surface_.id = ++id;
    }

    // Anything on the top layer that takes touches: a popup.
    static bool covered()
    {
        lv_obj_t *top = lv_layer_top();
        for (uint32_t i = 0; i < lv_obj_get_child_count(top); ++i) {
            lv_obj_t *child = lv_obj_get_child(top, static_cast<int32_t>(i));
            if (lv_obj_has_flag(child, LV_OBJ_FLAG_CLICKABLE) && !lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) return true;
        }
        return false;
    }

public:
    // Lives as long as `obj`. nullptr without memory: the element then stays empty.
    static NoteSurfaceView *create(lv_obj_t *obj, const NoteSurface &surface, const Look &look, const PadName *names = nullptr)
    {
        void *memory = heap_caps_malloc(sizeof(NoteSurfaceView), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (memory == nullptr) return nullptr;
        auto *view = new (memory) NoteSurfaceView(obj, surface, look);
        if (names != nullptr) memcpy(view->names_, names, sizeof(PadName) * surface.keyCount());
        lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE); // nothing below it gets the touch
        lv_obj_add_event_cb(obj, onDraw, LV_EVENT_DRAW_MAIN, view);
        lv_obj_add_event_cb(obj, [](lv_event_t *e) {
            auto *gone = static_cast<NoteSurfaceView *>(lv_event_get_user_data(e));
            std::erase(views(), gone);
            heap_caps_free(gone);
        }, LV_EVENT_DELETE, view);
        views().push_back(view);
        return view;
    }

    const NoteSurface &surface() const { return surface_; }

    // Another octave: fingers that are down keep their notes.
    void setNotes(const NoteSurface &surface)
    {
        surface_.first = surface.first;
        memcpy(surface_.notes, surface.notes, sizeof(surface_.notes));
        if (surface_.kind == NoteSurface::Pads) lv_obj_invalidate(obj_);
        else
            for (int i = 0; i < surface_.keyCount(); i += 12) {
                const lv_area_t a = labelArea(i);
                lv_obj_invalidate_area(obj_, &a);
            }
    }

    // While editing, a touch selects a pad (keyUnder()) instead of playing it.
    void setEditing(bool editing)
    {
        editing_ = editing;
        lv_obj_invalidate(obj_);
    }
    int keyUnder(const lv_point_t &point) const
    {
        NoteSurface placed = surface_;
        const lv_area_t b = box();
        placed.x = static_cast<int16_t>(b.x1);
        placed.y = static_cast<int16_t>(b.y1);
        return placed.keyAt(point.x, point.y);
    }

    // Every frame: what can be played now, and which keys are lit.
    static void tick()
    {
        static NoteSurface published[NotePlayer::kMaxSurfaces];
        static int publishedCount = 0;
        NoteSurfaceView *shown[NotePlayer::kMaxSurfaces];
        int count = 0;
        for (NoteSurfaceView *view : views()) {
            if (count == NotePlayer::kMaxSurfaces) break;
            if (!lv_obj_is_visible(view->obj_)) continue;
            NoteSurface &s = view->surface_;
            const lv_area_t b = view->box();
            lv_area_t seen = b;
            lv_obj_area_is_visible(view->obj_, &seen);
            s.x = static_cast<int16_t>(b.x1);
            s.y = static_cast<int16_t>(b.y1);
            s.w = static_cast<int16_t>(lv_area_get_width(&b));
            s.h = static_cast<int16_t>(lv_area_get_height(&b));
            s.visible = {static_cast<int16_t>(seen.x1), static_cast<int16_t>(seen.y1), static_cast<int16_t>(seen.x2),
                         static_cast<int16_t>(seen.y2)};
            shown[count++] = view;
        }
        if (count == 0 && publishedCount == 0) return;

        const bool blocked = covered();
        int next = 0;
        bool changed = false;
        for (int i = 0; i < count; ++i) {
            if (blocked || shown[i]->editing_) continue;
            if (next >= publishedCount || memcmp(&published[next], &shown[i]->surface_, sizeof(NoteSurface)) != 0) {
                published[next] = shown[i]->surface_;
                changed = true;
            }
            ++next;
        }
        changed |= next != publishedCount;
        publishedCount = next;
        uint64_t lit[NotePlayer::kMaxSurfaces] = {};
        int bend = 0, modulation = 0;
        NoteInput &input = NoteInput::get();
        input.locked([&](NotePlayer &player) {
            if (changed) player.setSurfaces(published, publishedCount);
            for (int i = 0; i < count; ++i) lit[i] = player.pressed(shown[i]->surface_);
            bend = player.bend();
            modulation = player.modulation();
        });
        input.playable.store(publishedCount > 0, std::memory_order_relaxed);
        for (int i = 0; i < count; ++i) {
            NoteSurfaceView &view = *shown[i];
            if (view.surface_.kind == NoteSurface::Bend) view.slideTo(bend);
            else if (view.surface_.kind == NoteSurface::Mod) view.slideTo(modulation);
            else view.light(lit[i]);
        }
    }
};
