#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "lvgl.h"
#include "touch_ui.hpp"
#include "touch_ui_widgets.hpp"

// Content of a sequencer or envelope widget on a page layout: the grid of a Pattern Sequencer, the
// step sliders of a Step Arpeggiator or the curve of an ADSR/Envelope. One LVGL object, drawn by
// hand, so that a change only redraws the cells it concerns. The preview in lcd-layout-editor.js
// (renderGrid, renderSteps, renderEnvelope) uses the same measures.
class UiWidgetViewCard
{
    enum class Gesture : uint8_t { None, Pending, Paint, Velocity, Slide, Point, Tap, Ignored };

    static constexpr int32_t kDirectionPx = 10;       // grid: finger travel that decides paint or velocity
    static constexpr int32_t kVelocityTravelPx = 150; // 0..10 V
    static constexpr int32_t kTapPx = 8;              // envelope: travel up to which a touch is a tap
    static constexpr int32_t kDoubleTapPx = 40;       // envelope: distance of the two taps
    static constexpr uint32_t kDoubleTapMs = 500;     // envelope: from the first release to the second
    static constexpr int32_t kCapHeight = 12;         // step slider
    static constexpr uint32_t kSettleMs = 200;        // until the engine's copy contains the last touch
    static constexpr uint32_t kCurveMs = 66;          // every redraw disturbs the audio

    lv_obj_t *obj_;
    UiPageControl control_;
    lv_color_t color_, textColor_;
    const lv_font_t *font_;
    bool playhead_, showValue_;
    WidgetView view_{}; // as drawn
    uint32_t sequence_ = 0, touchedTick_ = 0, curveTick_ = 0;
    Gesture gesture_ = Gesture::None;
    bool touched_ = false; // view_ holds a touch the engine may not have published yet
    lv_point_t start_{};
    const bool zoomed_ = false; // Envelope: the large view, see createZoomed()
    bool moved_ = false;        // Envelope: this touch is no tap any more
    lv_point_t tap_{};          // Envelope: last tap
    uint32_t tapTick_ = 0, dragTick_ = 0;
    int row_ = 0, column_ = 0;  // Grid: cell; Steps: column under the finger
    int movable_ = 0;           // Envelope: grabbed point
    bool paintActive_ = false;
    uint8_t startVelocity_ = 0; // also the velocity that is painted
    float startLevel_ = 0, startTime_ = 0, lastVolts_ = 0;

    lv_area_t box() const
    {
        lv_area_t area;
        lv_obj_get_coords(obj_, &area);
        if (zoomed_) area.y2 -= valuesHeight();
        return area;
    }
    static int32_t split(int32_t from, int32_t length, int part, int parts) { return from + length * part / parts; }

    void send(const char *key, float value) const
    {
        ui_send_control_param(control_.widget_id, control_.kind, view_.pattern, key, value);
    }
    void invalidate(const lv_area_t &area) const { lv_obj_invalidate_area(obj_, &area); }
    static lv_color_t neutral(int step) { return lv_color_hex((step / 4) % 2 != 0 ? 0x262c35 : 0x1a1f26); }

    static int32_t textWidth(const char *string, const lv_font_t *font)
    {
        lv_point_t size;
        lv_text_get_size(&size, string, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        return size.x;
    }
    void text(lv_layer_t *layer, const char *string, const lv_area_t &area, const lv_font_t *font, lv_color_t color) const
    {
        lv_draw_label_dsc_t dsc;
        lv_draw_label_dsc_init(&dsc);
        dsc.text = string;
        dsc.text_local = 1;
        dsc.font = font;
        dsc.color = color;
        dsc.align = LV_TEXT_ALIGN_CENTER;
        lv_draw_label(layer, &dsc, &area);
    }

    // ---- Value shown while a finger changes it ----

    lv_area_t noteArea() const
    {
        const lv_area_t b = box();
        const int32_t height = lv_font_get_line_height(ui_font(16)) + 2;
        // Grid: on the half the finger is not on.
        const bool bottom = view_.kind == WidgetView::Grid && row_ * 2 < view_.tracks;
        const int32_t y = bottom ? b.y2 - height + 1 : b.y1;
        return {b.x1, y, b.x2, y + height - 1};
    }
    void drawNote(lv_layer_t *layer) const
    {
        if (zoomed_) return; // see drawValues()
        char string[96];
        const auto hundredths = [](float value) { return static_cast<int>(lroundf(value * 100.0f)); };
        const int time = hundredths(view_.time[movable_]);
        if (gesture_ == Gesture::Velocity) {
            const int tenths = lroundf(view_.velocity[row_ * view_.steps + column_] / 2.55f);
            snprintf(string, sizeof(string), "Velocity %d.%d V", tenths / 10, tenths % 10);
        } else if (gesture_ != Gesture::Point) {
            return;
        } else if (!view_.adsr) {
            const int level = hundredths(view_.level[movable_]);
            snprintf(string, sizeof(string), "Level %d: %d.%02d V   Time %d: %d.%02d s", movable_ + 1, level / 100, level % 100,
                     movable_ + 1, time / 100, time % 100);
        } else if (movable_ == 1) {
            snprintf(string, sizeof(string), "Decay %d.%02d s   Sustain %d %%", time / 100, time % 100,
                     static_cast<int>(lroundf(view_.level[1] * 10.0f)));
        } else {
            snprintf(string, sizeof(string), "%s %d.%02d s", movable_ == 0 ? "Attack" : "Release", time / 100, time % 100);
        }
        const lv_area_t area = noteArea();
        const int32_t width = textWidth(string, ui_font(16)) + 12;
        const int32_t left = std::max(area.x1, (area.x1 + area.x2 - width) / 2);
        ui_fill_rect(layer, {left, area.y1, std::min(area.x2, left + width), area.y2}, UI_C_GROOVE, 3);
        text(layer, string, {area.x1, area.y1 + 1, area.x2, area.y2}, ui_font(16), UI_C_TEXT);
    }

    // ---- Grid ----

    lv_area_t cellArea(int row, int column) const
    {
        const lv_area_t b = box();
        const int32_t width = lv_area_get_width(&b), height = lv_area_get_height(&b);
        return {split(b.x1, width, column, view_.steps), split(b.y1, height, row, view_.tracks),
                split(b.x1, width, column + 1, view_.steps) - 2, split(b.y1, height, row + 1, view_.tracks) - 2};
    }
    void drawGrid(lv_layer_t *layer) const
    {
        for (int row = 0; row < view_.tracks; ++row)
            for (int column = 0; column < view_.steps; ++column) {
                lv_area_t area = cellArea(row, column);
                const lv_area_t &clip = layer->_clip_area;
                if (area.x2 < clip.x1 || area.x1 > clip.x2 || area.y2 < clip.y1 || area.y1 > clip.y2) continue;
                if (playhead_ && column == view_.playing) {
                    ui_fill_rect(layer, area, lv_color_hex(kPlayColor), 3);
                    area = {area.x1 + 2, area.y1 + 2, area.x2 - 2, area.y2 - 2};
                }
                const int cell = row * view_.steps + column;
                const bool active = view_.cellActive(cell);
                ui_fill_rect(layer, area, active ? lv_color_mix(color_, neutral(column), 60) : neutral(column), 2);
                if (!active) continue;
                const int32_t height = lv_area_get_height(&area);
                area.y1 = area.y2 + 1 - std::max<int32_t>(2, height * view_.velocity[cell] / 255);
                ui_fill_rect(layer, area, color_, 2);
            }
    }
    void setCell(int row, int column, bool active, uint8_t velocity)
    {
        const int cell = row * view_.steps + column;
        if (view_.cellActive(cell) == active && view_.velocity[cell] == velocity) return;
        const uint8_t bit = static_cast<uint8_t>(1u << (cell & 7));
        view_.active[cell >> 3] = static_cast<uint8_t>(active ? view_.active[cell >> 3] | bit : view_.active[cell >> 3] & ~bit);
        view_.velocity[cell] = velocity;
        invalidate(cellArea(row, column));
        char key[20];
        snprintf(key, sizeof(key), "cell%d", cell);
        const float volts = roundf(velocity / 2.55f) / 10.0f;
        send(key, active ? volts : -volts - 1.0f); // drumSequencerEncodedCell() in main.js
    }
    int columnAt(int32_t x) const
    {
        const lv_area_t b = box();
        return std::clamp<int>((x - b.x1) * view_.steps / lv_area_get_width(&b), 0, view_.steps - 1);
    }
    void touchGrid(lv_event_code_t code, const lv_point_t &point)
    {
        const lv_area_t b = box();
        if (code == LV_EVENT_PRESSED) {
            row_ = std::clamp<int>((point.y - b.y1) * view_.tracks / lv_area_get_height(&b), 0, view_.tracks - 1);
            column_ = columnAt(point.x);
            gesture_ = Gesture::Pending;
            return;
        }
        const int cell = row_ * view_.steps + column_;
        if (code == LV_EVENT_RELEASED) {
            if (gesture_ == Gesture::Pending) setCell(row_, column_, !view_.cellActive(cell), view_.velocity[cell]);
            return;
        }
        if (gesture_ == Gesture::Pending) {
            const int32_t dx = std::abs(point.x - start_.x), dy = std::abs(point.y - start_.y);
            if (std::max(dx, dy) < kDirectionPx) return;
            startVelocity_ = view_.velocity[cell];
            if (dx >= dy) {
                gesture_ = Gesture::Paint;
                paintActive_ = !view_.cellActive(cell);
                setCell(row_, column_, paintActive_, startVelocity_);
            } else {
                gesture_ = Gesture::Velocity;
                start_.y += point.y > start_.y ? kDirectionPx : -kDirectionPx; // no jump by the travel that decided the direction
                setCell(row_, column_, true, startVelocity_);
                invalidate(noteArea());
            }
        }
        if (gesture_ == Gesture::Paint) {
            for (const int target = columnAt(point.x); column_ != target;) {
                column_ += target > column_ ? 1 : -1;
                setCell(row_, column_, paintActive_, paintActive_ ? startVelocity_ : view_.velocity[row_ * view_.steps + column_]);
            }
        } else if (gesture_ == Gesture::Velocity) {
            // In steps of 0.1 V, as in the browser.
            const float volts = startVelocity_ / 25.5f + static_cast<float>(start_.y - point.y) * 10.0f / kVelocityTravelPx;
            setCell(row_, column_, true, static_cast<uint8_t>(lroundf(roundf(std::clamp(volts, 0.0f, 10.0f) * 10.0f) * 2.55f)));
            invalidate(noteArea());
        }
    }

    // ---- Step sliders ----

    // Text lines below the sliders: volts and note, or only the offset while Pitch is wired.
    // Too narrow for the columns: first the volts go, then the note.
    struct Lines { bool volts, note; int32_t height, track; };
    Lines lines() const
    {
        const lv_area_t b = box();
        const int32_t column = lv_area_get_width(&b) / view_.steps, height = lv_area_get_height(&b);
        const int32_t line = lv_font_get_line_height(font_);
        const auto fits = [&](const char *widest) {
            return textWidth(widest, font_) <= column;
        };
        Lines result{};
        result.height = line;
        result.note = showValue_ && fits(view_.pitchWired ? "+60" : "C#4") && height - line >= 40;
        result.volts = result.note && !view_.pitchWired && fits("10.00") && height - 2 * line >= 40;
        result.track = height - line * (result.note + result.volts);
        return result;
    }
    lv_area_t columnArea(int column) const
    {
        const lv_area_t b = box();
        const int32_t width = lv_area_get_width(&b);
        return {split(b.x1, width, column, view_.steps), b.y1, split(b.x1, width, column + 1, view_.steps) - 2, b.y2};
    }
    void drawSteps(lv_layer_t *layer) const
    {
        static constexpr const char *kNotes[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
        const Lines below = lines();
        for (int column = 0; column < view_.steps; ++column) {
            const lv_area_t area = columnArea(column);
            const lv_area_t &clip = layer->_clip_area;
            if (area.x2 < clip.x1 || area.x1 > clip.x2) continue;
            const float volts = view_.volts[column];
            const bool wired = (view_.wired >> column & 1) != 0;
            const bool skipped = view_.skipOnC0 && volts <= 0.0f;
            const int32_t width = lv_area_get_width(&area), middle = area.x1 + width / 2;
            const int32_t bottom = area.y1 + below.track - 1;
            if (playhead_ && column == view_.playing) {
                ui_fill_rect(layer, {area.x1, area.y1, area.x2, bottom}, lv_color_hex(kPlayColor), 3);
                ui_fill_rect(layer, {area.x1 + 2, area.y1 + 2, area.x2 - 2, bottom - 2}, neutral(column), 2);
            } else {
                ui_fill_rect(layer, {area.x1, area.y1, area.x2, bottom}, neutral(column), 3);
            }
            ui_fill_rect(layer, {middle - 3, area.y1 + 4, middle + 2, bottom - 4}, UI_C_GROOVE, 3);
            const int32_t cap = std::min<int32_t>(32, width - 6);
            const int32_t y = bottom - 4 - kCapHeight + 1 -
                              lroundf(static_cast<float>(below.track - 8 - kCapHeight) * std::clamp(volts * 0.1f, 0.0f, 1.0f));
            lv_color_t color = wired ? UI_C_DIM : color_;
            if (skipped) color = lv_color_mix(color, neutral(column), 90);
            ui_fill_rect(layer, {middle - cap / 2, y, middle - cap / 2 + cap - 1, y + kCapHeight - 1}, color, 2);
            if (!below.note) continue;
            char string[16];
            int32_t top = bottom + 1;
            if (below.volts) {
                snprintf(string, sizeof(string), "%.2f", static_cast<double>(volts));
                text(layer, string, {area.x1 - 4, top, area.x2 + 4, top + below.height - 1}, font_, skipped ? UI_C_DIM : textColor_);
                top += below.height;
            }
            if (view_.pitchWired) {
                snprintf(string, sizeof(string), "%+d", static_cast<int>(floorf((volts - 5.0f) / 5.0f * view_.maxSemitones + 0.5f)));
                if (string[1] == '0') snprintf(string, sizeof(string), "0");
            } else {
                const int midi = std::clamp(static_cast<int>(lroundf(volts * 12.0f)), 0, 127); // pitchCvToNoteName()
                snprintf(string, sizeof(string), "%s%d", kNotes[midi % 12], midi / 12 + kOctaveOffset);
            }
            text(layer, string, {area.x1 - 4, top, area.x2 + 4, top + below.height - 1}, font_, skipped || below.volts ? UI_C_DIM : textColor_);
        }
    }
    void setStep(int column, float volts)
    {
        if ((view_.wired >> column & 1) != 0) return;
        volts = std::clamp(volts, 0.0f, 10.0f);
        if (view_.snapToSemitones) { // stepCv() in StepArpeggiatorNode.h
            volts = view_.pitchWired && view_.maxSemitones > 0.0f
                        ? 5.0f + floorf((volts - 5.0f) * view_.maxSemitones / 5.0f + 0.5f) * 5.0f / view_.maxSemitones
                        : floorf(volts * 12.0f + 0.5f) / 12.0f;
            volts = std::clamp(volts, 0.0f, 10.0f);
        }
        if (view_.volts[column] == volts) return;
        view_.volts[column] = volts;
        invalidate(columnArea(column));
        char key[20];
        snprintf(key, sizeof(key), "step%d", column + 1);
        send(key, volts);
    }
    void touchSteps(lv_event_code_t code, const lv_point_t &point)
    {
        if (code == LV_EVENT_RELEASED) return;
        const lv_area_t b = box();
        const int32_t travel = std::max<int32_t>(1, lines().track - 8 - kCapHeight);
        const float volts = 10.0f * static_cast<float>(b.y1 + 4 + kCapHeight / 2 + travel - point.y) / static_cast<float>(travel);
        const int target = columnAt(point.x);
        if (code == LV_EVENT_PRESSED) {
            gesture_ = Gesture::Slide;
            column_ = target;
        }
        // A fast swipe skips columns: they get a straight line.
        const int from = column_, distance = std::abs(target - from);
        for (int i = 1; i < distance; ++i)
            setStep(from + (target > from ? i : -i), lastVolts_ + (volts - lastVolts_) * static_cast<float>(i) / static_cast<float>(distance));
        setStep(target, volts);
        column_ = target;
        lastVolts_ = volts;
    }

    // ---- Envelope ----

    int32_t pad() const { return zoomed_ ? 14 : 9; } // room for the points
    int32_t grabPx() const { return zoomed_ ? 45 : 30; }
    lv_point_t position(const WidgetView::Point &point) const
    {
        const lv_area_t b = box();
        return {b.x1 + pad() + (lv_area_get_width(&b) - 1 - 2 * pad()) * point.x / 1000,
                b.y2 - pad() - (lv_area_get_height(&b) - 1 - 2 * pad()) * point.y / 1000};
    }
    lv_point_t position(int index) const { return position(view_.point[index]); }
    static lv_area_t around(const lv_point_t &at, int32_t radius)
    {
        return {at.x - radius, at.y - radius, at.x + radius, at.y + radius};
    }
    int32_t liveRadius() const { return zoomed_ ? 9 : 6; }

    // Large view: all values below the curve, one column per point (ADSR: per value).
    const lv_font_t *valuesFont() const
    {
        const int32_t column = lv_obj_get_width(obj_) / 4;
        for (const int size : {24, 18, 14})
            if (textWidth("Release 10.000 s", ui_font(size)) <= column) return ui_font(size);
        return ui_font(12);
    }
    int32_t valuesHeight() const { return lv_font_get_line_height(valuesFont()) * (view_.adsr ? 1 : 2) + 8; }
    void drawValues(lv_layer_t *layer) const
    {
        const lv_font_t *font = valuesFont();
        const lv_area_t b = box();
        const int32_t width = lv_area_get_width(&b), line = lv_font_get_line_height(font);
        const auto cell = [&](int column, int row, const char *name, float value, const char *unit, int point) {
            const int digits = unit[0] == 's' ? 3 : unit[0] == 'V' ? 2 : 1;
            char string[48];
            snprintf(string, sizeof(string), "%s %.*f %s", name, digits, static_cast<double>(value), unit);
            const int32_t top = b.y2 + 7 + row * line;
            const lv_color_t color = (view_.wired >> point & 1) != 0 ? UI_C_DIM
                                     : gesture_ == Gesture::Point && point == movable_ ? color_ : UI_C_TEXT;
            text(layer, string, {split(b.x1, width, column, 4), top, split(b.x1, width, column + 1, 4) - 1, top + line - 1}, font, color);
        };
        if (view_.adsr) {
            cell(0, 0, "Attack", view_.time[0], "s", 0);
            cell(1, 0, "Decay", view_.time[1], "s", 1);
            cell(2, 0, "Sustain", view_.level[1] * 10.0f, "%", 1);
            cell(3, 0, "Release", view_.time[2], "s", 2);
            return;
        }
        for (int i = 0; i < 4; ++i) {
            char name[12];
            snprintf(name, sizeof(name), "Level %d", i + 1);
            cell(i, 0, name, view_.level[i], "V", i);
            snprintf(name, sizeof(name), "Time %d", i + 1);
            cell(i, 1, name, view_.time[i], "s", i);
        }
    }

    int32_t handleRadius() const { return zoomed_ ? 13 : 8; }

    // The curve moved from `before` to where it is now: redraws only the strips it passes through.
    // A redraw of the whole large view takes long enough to interrupt the audio.
    void invalidateCurve(const WidgetView::Point *before) const
    {
        constexpr int kStrips = 12; // LVGL redraws the whole screen beyond 32 areas
        const lv_area_t b = box();
        const int32_t width = lv_area_get_width(&b), margin = handleRadius() + 1;
        for (int strip = 0; strip < kStrips; ++strip) {
            const int32_t left = split(b.x1, width, strip, kStrips), right = split(b.x1, width, strip + 1, kStrips) - 1;
            int32_t top = INT32_MAX, bottom = INT32_MIN;
            for (int i = 0; i <= view_.movablePoints(); ++i) {
                if (memcmp(&before[i], &view_.point[i], 2 * sizeof(before[0])) == 0) continue;
                for (const WidgetView::Point *points : {before, static_cast<const WidgetView::Point *>(view_.point)}) {
                    const lv_point_t from = position(points[i]), to = position(points[i + 1]);
                    if (to.x < left - margin || from.x > right + margin) continue;
                    for (const int32_t x : {std::max(from.x, left - margin), std::min(to.x, right + margin)}) {
                        const int32_t y = to.x == from.x ? from.y : from.y + (to.y - from.y) * (x - from.x) / (to.x - from.x);
                        top = std::min(top, y);
                        bottom = std::max(bottom, y);
                    }
                    if (to.x == from.x) {
                        top = std::min(top, to.y);
                        bottom = std::max(bottom, to.y);
                    }
                }
            }
            if (top <= bottom) invalidate({left, std::max(b.y1, top - margin), right, std::min(b.y2, bottom + margin)});
        }
    }
    void invalidateValues(int first, int last) const // columns of the large view
    {
        const lv_area_t b = box();
        const int32_t width = lv_area_get_width(&b);
        invalidate({split(b.x1, width, first, 4), b.y2 + 1, split(b.x1, width, last + 1, 4) - 1, b.y2 + valuesHeight()});
    }
    // The grabbed point and its value as text.
    void invalidateGrabbed() const
    {
        invalidate(around(position(view_.pointIndex(movable_)), handleRadius()));
        if (!zoomed_) invalidate(noteArea());
        else if (view_.adsr) invalidateValues(movable_ == 2 ? 3 : movable_, movable_ == 0 ? 0 : movable_ + 1);
        else invalidateValues(movable_, movable_);
    }

    // Moves the dot of the sounding note without redrawing the curve.
    void setLive(const WidgetView &next)
    {
        const lv_point_t from = position(view_.livePoint());
        view_.liveSegment = next.liveSegment;
        view_.liveProgress = next.liveProgress;
        const lv_point_t to = position(view_.livePoint());
        if (!playhead_ || (from.x == to.x && from.y == to.y)) return;
        const int32_t radius = liveRadius();
        const lv_area_t before = around(from, radius), after = around(to, radius);
        if (std::max(std::abs(from.x - to.x), std::abs(from.y - to.y)) > 2 * radius) {
            invalidate(before);
            invalidate(after);
        } else {
            invalidate({std::min(before.x1, after.x1), std::min(before.y1, after.y1),
                        std::max(before.x2, after.x2), std::max(before.y2, after.y2)});
        }
    }
    void drawEnvelope(lv_layer_t *layer) const
    {
        const lv_area_t b = box();
        ui_fill_rect(layer, b, UI_C_GROOVE, 3);
        for (int i = 1; i <= 3; ++i) {
            const int32_t y = b.y1 + pad() + (lv_area_get_height(&b) - 1 - 2 * pad()) * i / 4;
            ui_fill_rect(layer, {b.x1 + pad(), y, b.x2 - pad(), y}, UI_C_LINE);
        }
        const int movable = view_.movablePoints();
        for (int i = 0; i <= movable; ++i) {
            const lv_point_t from = position(i), to = position(i + 1);
            lv_draw_line_dsc_t dsc;
            lv_draw_line_dsc_init(&dsc);
            dsc.color = i == movable - 1 ? lv_color_mix(color_, UI_C_GROOVE, 120) : color_; // the plateau has no time
            dsc.width = zoomed_ ? 5 : 3;
            dsc.round_start = dsc.round_end = 1;
            dsc.p1.x = from.x;
            dsc.p1.y = from.y;
            dsc.p2.x = to.x;
            dsc.p2.y = to.y;
            lv_draw_line(layer, &dsc);
        }
        for (int i = 0; i < movable; ++i) {
            const lv_point_t at = position(view_.pointIndex(i));
            const auto dot = [&](int32_t radius, lv_color_t color) {
                ui_fill_rect(layer, around(at, radius), color, LV_RADIUS_CIRCLE);
            };
            if ((view_.wired >> i & 1) != 0) dot(zoomed_ ? 5 : 3, UI_C_DIM);
            else {
                dot(handleRadius(), color_);
                dot(zoomed_ ? 9 : 5, gesture_ == Gesture::Point && i == movable_ ? color_ : UI_C_TEXT);
            }
        }
        if (playhead_) {
            const lv_point_t at = position(view_.livePoint());
            ui_fill_rect(layer, around(at, liveRadius()), UI_C_GROOVE, LV_RADIUS_CIRCLE);
            ui_fill_rect(layer, around(at, liveRadius() - 2), lv_color_hex(kPlayColor), LV_RADIUS_CIRCLE);
        }
        if (zoomed_) drawValues(layer);
    }

    // Own detection: LVGL's double click wants both taps within 10 px, too close for a finger.
    void tapped(const lv_point_t &point)
    {
        const uint32_t now = lv_tick_get();
        const bool second = tapTick_ != 0 && now - tapTick_ < kDoubleTapMs && std::abs(point.x - tap_.x) < kDoubleTapPx &&
                            std::abs(point.y - tap_.y) < kDoubleTapPx;
        tapTick_ = second ? 0 : std::max<uint32_t>(now, 1);
        tap_ = point;
        if (second && onDoubleTap != nullptr) onDoubleTap(*this);
    }
    void touchEnvelope(lv_event_code_t code, const lv_point_t &point)
    {
        if (code == LV_EVENT_PRESSED) {
            moved_ = false;
            gesture_ = Gesture::Tap;
            int64_t best = grabPx() * grabPx() + 1;
            for (int i = 0; i < view_.movablePoints(); ++i) {
                if ((view_.wired >> i & 1) != 0) continue;
                const lv_point_t at = position(view_.pointIndex(i));
                const int64_t dx = at.x - point.x, dy = at.y - point.y, distance = dx * dx + dy * dy;
                if (distance > best || distance > grabPx() * grabPx()) continue; // equal: the right one
                best = distance;
                movable_ = i;
                gesture_ = Gesture::Point;
            }
            if (gesture_ != Gesture::Point) return;
            startLevel_ = view_.level[movable_];
            startTime_ = view_.time[movable_];
            invalidateGrabbed();
            return;
        }
        if (code == LV_EVENT_RELEASED && !moved_) {
            tapped(point);
            return;
        }
        if (!moved_) { // a tap must not change anything
            const int32_t dx = point.x - start_.x, dy = point.y - start_.y;
            if (std::max(std::abs(dx), std::abs(dy)) <= kTapPx) return;
            moved_ = true;
            start_.x += std::clamp<int32_t>(dx, -kTapPx, kTapPx); // no jump by that travel
            start_.y += std::clamp<int32_t>(dy, -kTapPx, kTapPx);
        }
        if (gesture_ != Gesture::Point) return;
        const uint32_t now = lv_tick_get();
        if (code == LV_EVENT_PRESSING && now - dragTick_ < kCurveMs) return;
        dragTick_ = now;
        const lv_area_t b = box();
        const float width = static_cast<float>(lv_area_get_width(&b) - 1 - 2 * pad()) * view_.segmentWidth() / 1000.0f;
        const float height = static_cast<float>(lv_area_get_height(&b) - 1 - 2 * pad());
        if (width < 1.0f || height < 1.0f) return;
        const float maximum = view_.timeMax[movable_];
        const float time = std::clamp(startTime_ + static_cast<float>(point.x - start_.x) * maximum / width, 0.001f, maximum);
        const float level = std::clamp(startLevel_ + static_cast<float>(start_.y - point.y) * 10.0f / height, 0.0f, 10.0f);
        const bool hasLevel = !view_.adsr || movable_ == 1;
        const bool timeMoved = time != view_.time[movable_] && point.x != start_.x;
        const bool levelMoved = hasLevel && level != view_.level[movable_] && point.y != start_.y;
        char key[20];
        if (timeMoved) {
            view_.time[movable_] = time;
            if (view_.adsr) snprintf(key, sizeof(key), "%s", movable_ == 0 ? "attack" : movable_ == 1 ? "decay" : "release");
            else snprintf(key, sizeof(key), "time%d", movable_ + 1);
            send(key, time);
        }
        if (levelMoved) {
            view_.level[movable_] = level;
            if (view_.adsr) snprintf(key, sizeof(key), "sustain");
            else snprintf(key, sizeof(key), "level%d", movable_ + 1);
            send(key, view_.adsr ? level * 0.1f : level);
        }
        if (!timeMoved && !levelMoved) return;
        WidgetView::Point before[6];
        memcpy(before, view_.point, sizeof(before));
        view_.updatePoints();
        invalidateCurve(before);
        invalidateGrabbed();
    }

    // ---- Events ----

    static UiWidgetViewCard &self(lv_event_t *e) { return *static_cast<UiWidgetViewCard *>(lv_event_get_user_data(e)); }

    static void onDraw(lv_event_t *e)
    {
        const UiWidgetViewCard &card = self(e);
        lv_layer_t *layer = lv_event_get_layer(e);
        if (card.view_.kind == WidgetView::Grid) card.drawGrid(layer);
        else if (card.view_.kind == WidgetView::Steps) card.drawSteps(layer);
        else if (card.view_.kind == WidgetView::Envelope) card.drawEnvelope(layer);
        else return; // nothing received from the engine yet
        card.drawNote(layer);
    }

    static void onTouch(lv_event_t *e)
    {
        UiWidgetViewCard &card = self(e);
        const lv_event_code_t code = lv_event_get_code(e);
        if (card.view_.kind == WidgetView::None) return;
        lv_point_t point{};
        lv_indev_get_point(lv_indev_active(), &point);
        if (code == LV_EVENT_PRESSED) {
            card.gesture_ = Gesture::None;
            card.start_ = point;
        } else if (card.gesture_ == Gesture::None || card.gesture_ == Gesture::Ignored) {
            if (code != LV_EVENT_PRESSING) card.gesture_ = Gesture::None;
            return;
        }
        if (code != LV_EVENT_PRESS_LOST) {
            if (card.view_.kind == WidgetView::Grid) card.touchGrid(code, point);
            else if (card.view_.kind == WidgetView::Steps) card.touchSteps(code, point);
            else card.touchEnvelope(code, point);
        }
        card.touched_ = true;
        card.touchedTick_ = lv_tick_get();
        if (code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
        if (card.gesture_ == Gesture::Velocity) card.invalidate(card.noteArea());
        if (card.gesture_ == Gesture::Point) card.invalidateGrabbed();
        card.gesture_ = Gesture::None;
    }

    void setPlaying(int8_t playing)
    {
        const int8_t before = view_.playing;
        if (before == playing) return;
        view_.playing = playing;
        if (!playhead_) return;
        const lv_area_t b = box();
        for (const int step : {static_cast<int>(before), static_cast<int>(playing)}) {
            if (step < 0 || step >= view_.steps) continue;
            lv_area_t area = columnArea(step);
            area.y2 = view_.kind == WidgetView::Steps ? b.y1 + lines().track - 1 : b.y2;
            invalidate(area);
        }
    }

    UiWidgetViewCard(lv_obj_t *obj, const UiPageControl &control, const UiLayoutItem &item)
        : obj_(obj), control_(control),
          color_(lv_color_hex(item.color != UI_LAYOUT_COLOR_DEFAULT ? item.color : kDefaultColor)),
          textColor_(item.text_color != UI_LAYOUT_COLOR_DEFAULT ? lv_color_hex(item.text_color) : UI_C_TEXT),
          font_(ui_font(item.value_font)), playhead_(item.playhead), showValue_(item.show_value) {}
    UiWidgetViewCard(lv_obj_t *obj, const UiWidgetViewCard &source)
        : obj_(obj), control_(source.control_), color_(source.color_), textColor_(source.textColor_), font_(source.font_),
          playhead_(source.playhead_), showValue_(source.showValue_), view_(source.view_), zoomed_(true) {}

    template <typename... Arguments>
    static UiWidgetViewCard *make(lv_obj_t *obj, const Arguments &...arguments)
    {
        void *memory = heap_caps_malloc(sizeof(UiWidgetViewCard), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (memory == nullptr) return nullptr;
        auto *card = new (memory) UiWidgetViewCard(obj, arguments...);
        lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(obj, onDraw, LV_EVENT_DRAW_MAIN, card);
        for (const lv_event_code_t code : {LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST})
            lv_obj_add_event_cb(obj, onTouch, code, card);
        lv_obj_add_event_cb(obj, [](lv_event_t *e) { heap_caps_free(&self(e)); }, LV_EVENT_DELETE, card);
        return card;
    }

public:
    static constexpr uint32_t kDefaultColor = 0x38bdf8; // as in the web UI
    static constexpr uint32_t kPlayColor = 0x4ade80;
    static constexpr int kOctaveOffset = -1;

    // Lives as long as `obj`. nullptr without memory: the element then stays empty.
    static UiWidgetViewCard *create(lv_obj_t *obj, const UiPageControl &control, const UiLayoutItem &item)
    {
        return make(obj, control, item);
    }
    // The same envelope once more in `obj`, large and with its values, for fine adjustment.
    static UiWidgetViewCard *createZoomed(lv_obj_t *obj, const UiWidgetViewCard &source) { return make(obj, source); }

    static inline void (*onDoubleTap)(const UiWidgetViewCard &card) = nullptr; // on an envelope
    const char *name() const { return control_.name; }
    bool zoomed() const { return zoomed_; }

    // Takes over what the engine has published for `slot` (see ui_watch_widgets()).
    void update(uint8_t slot, uint32_t now)
    {
        if (view_.kind == WidgetView::Envelope && now - curveTick_ < kCurveMs) return;
        const bool settling = gesture_ != Gesture::None || (touched_ && now - touchedTick_ < kSettleMs);
        if (touched_ && !settling) {
            touched_ = false;
            sequence_ = 0; // compare once more: copies were skipped meanwhile
        }
        WidgetView next;
        if (!ui_read_widget_view(slot, control_.widget_id, &next, &sequence_)) return;
        curveTick_ = now;
        const bool samePattern = next.kind == view_.kind && next.pattern == view_.pattern && next.steps == view_.steps &&
                                 next.tracks == view_.tracks;
        if (settling && samePattern) { // the finger is newer
            if (next.kind == WidgetView::Envelope) setLive(next);
            else setPlaying(next.playing);
            return;
        }
        if (gesture_ != Gesture::None) gesture_ = Gesture::Ignored; // meant for the previous pattern
        const bool sameShape = next.kind == view_.kind && next.steps == view_.steps && next.tracks == view_.tracks &&
                               next.pitchWired == view_.pitchWired && next.skipOnC0 == view_.skipOnC0 &&
                               next.maxSemitones == view_.maxSemitones;
        if (!sameShape || next.kind == WidgetView::Envelope) {
            if (next.wired != view_.wired || !sameShape) {
                lv_obj_invalidate(obj_);
                view_ = next;
                return;
            }
            setLive(next);
            const WidgetView before = view_;
            view_ = next;
            if (memcmp(next.point, before.point, sizeof(next.point)) != 0) invalidateCurve(before.point);
            if (zoomed_ && (memcmp(next.time, before.time, sizeof(next.time)) != 0 || memcmp(next.level, before.level, sizeof(next.level)) != 0))
                invalidateValues(0, 3);
            return;
        }
        setPlaying(next.playing);
        const WidgetView before = view_;
        view_ = next;
        if (next.kind == WidgetView::Grid) {
            for (int cell = 0; cell < next.steps * next.tracks; ++cell)
                if (next.cellActive(cell) != before.cellActive(cell) ||
                    (next.cellActive(cell) && next.velocity[cell] != before.velocity[cell]))
                    invalidate(cellArea(cell / next.steps, cell % next.steps));
        } else {
            for (int step = 0; step < next.steps; ++step)
                if (next.volts[step] != before.volts[step] || ((next.wired ^ before.wired) >> step & 1) != 0)
                    invalidate(columnArea(step));
        }
    }
};
