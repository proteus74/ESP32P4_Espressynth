#pragma once

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "NoteSurfaceView.h"

// Keyboard and pads that are there with every preset. The settings belong to the device, not to
// the preset. One object, used on the LVGL task only.
class PlayPage
{
public:
    static constexpr int kPads = 16; // 4 x 4

    // Written to flash as it is: a change of the layout needs another kVersion.
    struct Settings
    {
        static constexpr uint32_t kVersion = 1;
        uint32_t version = kVersion;
        bool pads = false; // the view shown last
        bool velocityByPosition = true, strips = true, scalePads = false;
        uint8_t octaves = 2, first = 48, channel = 0;
        uint8_t root = 0, scale = 1, padFirst = 48; // pads with a scale start at padFirst + root
        uint8_t notes[kPads] = {};                  // drum pads
        PadName names[kPads] = {};
        Settings()
        {
            for (int i = 0; i < kPads; ++i) {
                notes[i] = static_cast<uint8_t>(36 + i);
                snprintf(names[i], sizeof(names[i]), "%s", drumName(notes[i]));
            }
        }
    };

    void (*onStore)(const Settings &settings) = nullptr;
    void (*onRename)(int pad, const char *name) = nullptr; // asks for a name, then calls setPadName()

    void build(lv_obj_t *parent, int32_t width, int32_t height, const Settings &settings)
    {
        self_ = this;
        settings_ = settings;
        sanitize();
        width_ = width;
        height_ = height;
        root_ = ui_box(parent);
        lv_obj_set_size(root_, LV_PCT(100), LV_PCT(100));
        lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t *bar = ui_flex(root_, LV_FLEX_FLOW_ROW, 6);
        lv_obj_set_size(bar, width, kBarHeight);
        lv_obj_set_style_pad_all(bar, 4, 0);
        const auto button = [bar](const char *text, int32_t w, lv_event_cb_t action, intptr_t data = 0) {
            lv_obj_t *obj = ui_button(bar, text, &lv_font_montserrat_18);
            lv_obj_set_size(obj, w, LV_PCT(100));
            lv_obj_set_style_pad_hor(obj, 0, 0);
            lv_obj_add_event_cb(obj, action, LV_EVENT_CLICKED, reinterpret_cast<void *>(data));
            return obj;
        };
        const auto choose = [](lv_event_t *e) { self_->showView(lv_event_get_user_data(e) != nullptr); };
        const auto octave = [](lv_event_t *e) { self_->shift(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)))); };
        view_[0] = button("Keys", 72, choose, 0);
        view_[1] = button("Pads", 72, choose, 1);
        octave_[0] = button(LV_SYMBOL_MINUS, 56, octave, -12);
        start_ = ui_line(bar, &lv_font_montserrat_18, 52, LV_TEXT_ALIGN_CENTER);
        octave_[1] = button(LV_SYMBOL_PLUS, 56, octave, 12);
        hold_ = button("Hold", 76, [](lv_event_t *) { self_->toggleHold(); });
        edit_ = button("Edit", 72, [](lv_event_t *) { self_->toggleEdit(); });
        lv_obj_set_flex_grow(ui_box(bar), 1);
        button(LV_SYMBOL_SETTINGS, 56, [](lv_event_t *) { self_->openSettings(); });
        body_ = ui_box(root_);
        lv_obj_set_pos(body_, 0, kBarHeight);
        lv_obj_set_size(body_, width, height - kBarHeight);
        rebuild();
    }

    void setHidden(bool hidden)
    {
        if (hidden && editing_) toggleEdit();
        lv_obj_set_flag(root_, LV_OBJ_FLAG_HIDDEN, hidden);
    }

    void setPadName(int pad, const char *name)
    {
        snprintf(settings_.names[pad], sizeof(settings_.names[pad]), "%s", name);
        rebuild();
        store();
    }

private:
    static constexpr int32_t kBarHeight = 56, kStripWidth = 48;
    enum Row : intptr_t { Octaves, Channel, Velocity, Strips, PadMode, Root, Scale, PadNote };
    static constexpr const char *kScaleNames[] = { // = nodes::quantizer::kScaleMasks
        "Chromatic", "Major", "Minor", "Harmonic Minor", "Melodic Minor", "Major Pentatonic", "Minor Pentatonic",
        "Blues", "Dorian", "Phrygian", "Lydian", "Mixolydian", "Whole Tone"};

    static inline PlayPage *self_ = nullptr;
    Settings settings_;
    int32_t width_ = 0, height_ = 0;
    lv_obj_t *root_ = nullptr, *body_ = nullptr;
    lv_obj_t *view_[2] = {}, *octave_[2] = {}, *start_ = nullptr, *hold_ = nullptr, *edit_ = nullptr;
    lv_obj_t *box_ = nullptr;           // open popup
    lv_obj_t *values_[PadNote + 1] = {}; // in box_
    NoteSurfaceView *surface_ = nullptr;
    lv_obj_t *name_ = nullptr;          // label in box_
    bool editing_ = false;
    int pad_ = 0; // being edited

    void store() const
    {
        if (onStore != nullptr) onStore(settings_);
    }

    void sanitize()
    {
        Settings &s = settings_;
        if (s.version != Settings::kVersion) s = Settings();
        s.octaves = std::clamp<uint8_t>(s.octaves, 1, 3);
        s.channel &= 15;
        s.root %= 12;
        s.scale = std::min<uint8_t>(s.scale, std::size(kScaleNames) - 1);
        s.first = static_cast<uint8_t>(std::min(s.first / 12 * 12, 120 - 12 * (s.octaves - 1)));
        s.padFirst = static_cast<uint8_t>(std::min(s.padFirst / 12 * 12, 96));
        for (int i = 0; i < kPads; ++i) {
            s.notes[i] &= 127;
            s.names[i][sizeof(PadName) - 1] = '\0';
        }
    }

    NoteSurface notes() const
    {
        NoteSurface surface;
        surface.kind = settings_.pads ? NoteSurface::Pads : NoteSurface::Keys;
        surface.channel = settings_.channel;
        surface.velocityByPosition = settings_.velocityByPosition;
        surface.holdable = true;
        surface.octaves = settings_.octaves;
        surface.first = settings_.first;
        if (!settings_.pads) return surface;
        surface.first = settings_.padFirst + settings_.root;
        if (settings_.scalePads) surface.fillScale(surface.first, ui_scale_mask(settings_.scale));
        else std::copy_n(settings_.notes, kPads, surface.notes);
        return surface;
    }

    void showStart()
    {
        char text[8] = "";
        if (!settings_.pads || settings_.scalePads) noteName(notes().first, text, sizeof(text));
        lv_label_set_text(start_, text);
    }

    void rebuild()
    {
        const UiStripRedraw strips(root_);
        lv_obj_clean(body_);
        const NoteSurface surface = notes();
        const bool drums = settings_.pads && !settings_.scalePads;
        if (!drums) editing_ = false;
        lv_obj_set_state(view_[0], LV_STATE_CHECKED, !settings_.pads);
        lv_obj_set_state(view_[1], LV_STATE_CHECKED, settings_.pads);
        for (lv_obj_t *button : octave_) lv_obj_set_state(button, LV_STATE_DISABLED, drums);
        lv_obj_set_flag(edit_, LV_OBJ_FLAG_HIDDEN, !drums);
        lv_obj_set_state(edit_, LV_STATE_CHECKED, editing_);
        showStart();

        const int32_t height = height_ - kBarHeight - 4;
        int32_t x = 4;
        if (!settings_.pads && settings_.strips)
            for (const NoteSurface::Kind kind : {NoteSurface::Bend, NoteSurface::Mod}) {
                NoteSurface strip = surface;
                strip.kind = kind;
                NoteSurfaceView::Look look;
                look.font = &lv_font_montserrat_14;
                NoteSurfaceView::create(place(x, kStripWidth, height), strip, look);
                x += kStripWidth + 4;
            }
        NoteSurfaceView::Look look;
        if (settings_.pads) look.font = &lv_font_montserrat_24;
        lv_obj_t *obj = place(x, width_ - x - 4, height);
        surface_ = NoteSurfaceView::create(obj, surface, look, drums ? settings_.names : nullptr);
        if (surface_ == nullptr) return;
        if (editing_) surface_->setEditing(true);
        lv_obj_add_event_cb(obj, [](lv_event_t *) {
            lv_point_t point;
            lv_indev_get_point(lv_indev_active(), &point);
            const int pad = self_->editing_ ? self_->surface_->keyUnder(point) : -1;
            if (pad >= 0) self_->openPad(pad);
        }, LV_EVENT_CLICKED, nullptr);
    }

    lv_obj_t *place(int32_t x, int32_t width, int32_t height) const
    {
        lv_obj_t *obj = ui_box(body_);
        lv_obj_set_pos(obj, x, 0);
        lv_obj_set_size(obj, width, height);
        return obj;
    }

    void showView(bool pads)
    {
        if (settings_.pads == pads) return;
        settings_.pads = pads;
        rebuild();
        store();
    }

    void shift(int semitones)
    {
        uint8_t &first = settings_.pads ? settings_.padFirst : settings_.first;
        const int highest = settings_.pads ? 96 : 120 - 12 * (settings_.octaves - 1), wanted = first + semitones;
        if (wanted < 0 || wanted > highest) return;
        first = static_cast<uint8_t>(wanted);
        if (surface_ != nullptr) surface_->setNotes(notes());
        showStart();
        store();
    }

    void toggleHold()
    {
        const bool on = NoteInput::get().locked([](NotePlayer &player) {
            player.setHold(!player.hold());
            return player.hold();
        });
        lv_obj_set_state(hold_, LV_STATE_CHECKED, on);
    }

    void toggleEdit()
    {
        editing_ = !editing_;
        lv_obj_set_state(edit_, LV_STATE_CHECKED, editing_);
        if (surface_ != nullptr) surface_->setEditing(editing_);
    }

    // ---- Popups: one line per setting, "-  value  +" ----

    void valueText(Row row, char *out, size_t size) const
    {
        const Settings &s = settings_;
        switch (row) {
        case Octaves: snprintf(out, size, "%u", s.octaves); break;
        case Channel: snprintf(out, size, "%u", s.channel + 1u); break;
        case Velocity: snprintf(out, size, "%s", s.velocityByPosition ? "By position" : "Fixed (100)"); break;
        case Strips: snprintf(out, size, "%s", s.strips ? "On" : "Off"); break;
        case PadMode: snprintf(out, size, "%s", s.scalePads ? "Scale" : "Drums"); break;
        case Root:
            noteName(s.root + 12, out, size); // "C#0"
            out[strlen(out) - 1] = '\0';
            break;
        case Scale: snprintf(out, size, "%s", kScaleNames[s.scale]); break;
        case PadNote: noteName(s.notes[pad_], out, size); break;
        }
    }

    void step(Row row, int direction)
    {
        Settings &s = settings_;
        const auto within = [direction](uint8_t &value, int min, int max) {
            value = static_cast<uint8_t>(std::clamp(value + direction, min, max));
        };
        const auto around = [direction](uint8_t &value, int count) {
            value = static_cast<uint8_t>((value + direction + count) % count);
        };
        switch (row) {
        case Octaves: within(s.octaves, 1, 3); break;
        case Channel: within(s.channel, 0, 15); break;
        case Velocity: s.velocityByPosition = !s.velocityByPosition; break;
        case Strips: s.strips = !s.strips; break;
        case PadMode: s.scalePads = !s.scalePads; break;
        case Root: around(s.root, 12); break;
        case Scale: around(s.scale, std::size(kScaleNames)); break;
        case PadNote: {
            // An own name stays, that of the instrument follows the note.
            const bool standard = strcmp(s.names[pad_], drumName(s.notes[pad_])) == 0;
            within(s.notes[pad_], 0, 127);
            if (standard) snprintf(s.names[pad_], sizeof(PadName), "%s", drumName(s.notes[pad_]));
            showName();
            break;
        }
        }
        sanitize();
        showValue(row);
    }

    void showName() const { lv_label_set_text(name_, settings_.names[pad_][0] != '\0' ? settings_.names[pad_] : "None"); }

    void showValue(Row row) const
    {
        char text[24];
        valueText(row, text, sizeof(text));
        lv_label_set_text(values_[row], text);
    }

    void addRow(Row row, const char *caption)
    {
        lv_obj_t *line = ui_flex(lv_msgbox_get_content(box_), LV_FLEX_FLOW_ROW, 8);
        lv_obj_set_size(line, LV_PCT(100), 52);
        lv_obj_set_flex_grow(ui_label(line, caption, &lv_font_montserrat_18), 1);
        const auto button = [line, row](const char *symbol, bool up) {
            lv_obj_t *obj = ui_button(line, symbol, &lv_font_montserrat_18);
            lv_obj_set_size(obj, 60, 48);
            const auto action = [](lv_event_t *e) {
                const auto data = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
                self_->step(static_cast<Row>(data >> 1), data & 1 ? 1 : -1);
            };
            void *data = reinterpret_cast<void *>(static_cast<intptr_t>(row) << 1 | static_cast<intptr_t>(up));
            lv_obj_add_event_cb(obj, action, LV_EVENT_PRESSED, data);
            if (row == PadNote) lv_obj_add_event_cb(obj, action, LV_EVENT_LONG_PRESSED_REPEAT, data);
        };
        button(LV_SYMBOL_MINUS, false);
        values_[row] = ui_line(line, &lv_font_montserrat_18, 180, LV_TEXT_ALIGN_CENTER);
        button(LV_SYMBOL_PLUS, true);
        showValue(row);
    }

    // The page takes over what was set when the popup closes.
    bool openBox(const char *title)
    {
        if (box_ != nullptr) return false;
        box_ = ui_popup(title, true);
        lv_obj_set_width(box_, std::min<int32_t>(540, lv_display_get_horizontal_resolution(nullptr) - 40));
        lv_obj_add_event_cb(box_, [](lv_event_t *) {
            self_->box_ = nullptr;
            // After the box is gone: deleting it switches the drawing off and on again.
            lv_async_call([](void *) {
                self_->rebuild();
                self_->store();
            }, nullptr);
        }, LV_EVENT_DELETE, nullptr);
        return true;
    }

    void openSettings()
    {
        if (!openBox(settings_.pads ? "Pads" : "Keyboard")) return;
        if (settings_.pads) {
            addRow(PadMode, "Notes");
            addRow(Root, "Root of the scale");
            addRow(Scale, "Scale");
        } else {
            addRow(Octaves, "Octaves");
            addRow(Strips, "Pitch bend and modulation");
        }
        addRow(Channel, "MIDI channel");
        addRow(Velocity, "Velocity");
        ui_popup_show(box_);
    }

    void openPad(int pad)
    {
        char title[16];
        snprintf(title, sizeof(title), "Pad %d", pad + 1);
        if (!openBox(title)) return;
        pad_ = pad;
        addRow(PadNote, "Note");
        lv_obj_t *line = ui_flex(lv_msgbox_get_content(box_), LV_FLEX_FLOW_ROW, 8);
        lv_obj_set_size(line, LV_PCT(100), 52);
        lv_obj_set_flex_grow(ui_label(line, "Name", &lv_font_montserrat_18), 1);
        lv_obj_t *name = ui_button(line, "", &lv_font_montserrat_18);
        name_ = lv_obj_get_child(name, 0);
        showName();
        lv_obj_set_size(name, 316, 48);
        lv_obj_add_event_cb(name, [](lv_event_t *) {
            if (self_->onRename != nullptr) self_->onRename(self_->pad_, self_->settings_.names[self_->pad_]);
            if (self_->box_ != nullptr) ui_popup_close_async(self_->box_);
        }, LV_EVENT_CLICKED, nullptr);
        ui_popup_show(box_);
    }
};
