#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

// Turns fingers on the touch panel into notes: keyboards, pads and the pitch bend / modulation
// strips. Pure logic without LVGL or ESP-IDF (tested natively by note-player-native.test.mjs). The
// touch task feeds it, NoteSurfaceView.h draws it; the caller locks.

struct NoteRect
{
    int16_t x1, y1, x2, y2; // inclusive
    bool contains(int x, int y) const { return x >= x1 && x <= x2 && y >= y1 && y <= y2; }
};

// One playable area on the display.
struct NoteSurface
{
    enum Kind : uint8_t { Keys, Pads, Bend, Mod };
    static constexpr int kMaxPads = 64;
    static constexpr uint8_t kNoNote = 255;

    uint8_t id = 0; // finger keeps its area by this
    Kind kind = Keys;
    uint8_t channel = 0; // 0-15
    bool velocityByPosition = true; // near the bottom of a key = loud; false = 100
    bool holdable = false;          // follows NotePlayer::setHold()
    uint8_t first = 48;             // Keys: the leftmost C
    uint8_t octaves = 2;            // Keys
    uint8_t rows = 4, columns = 4;  // Pads
    uint8_t notes[kMaxPads] = {};   // Pads: from the bottom left, row by row
    int16_t x = 0, y = 0, w = 0, h = 0;
    NoteRect visible = {0, 0, 32767, 32767}; // the part that takes fingers

    int keyCount() const { return kind == Keys ? octaves * 12 : kind == Pads ? rows * columns : 0; }
    int note(int key) const
    {
        const int value = kind == Keys ? first + key : notes[key];
        return value < 128 ? value : -1;
    }
    static bool black(int key) { return (0x54A >> (key % 12)) & 1; }

    // Where key `index` is, relative to the area. A white key includes what a black one covers.
    NoteRect key(int index) const
    {
        const auto at = [](int length, int part, int parts) { return static_cast<int16_t>(length * part / parts); };
        if (kind == Pads)
        {
            const int column = index % columns, row = rows - 1 - index / columns;
            return {at(w, column, columns), at(h, row, rows), static_cast<int16_t>(at(w, column + 1, columns) - 1),
                    static_cast<int16_t>(at(h, row + 1, rows) - 1)};
        }
        static constexpr uint8_t kWhite[12] = {0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6, 6}; // black: the white key right of it
        const int whites = octaves * 7, position = index / 12 * 7 + kWhite[index % 12];
        if (!black(index))
            return {at(w, position, whites), 0, static_cast<int16_t>(at(w, position + 1, whites) - 1), static_cast<int16_t>(h - 1)};
        const int16_t centre = at(w, position, whites), half = static_cast<int16_t>(w * 3 / (whites * 10));
        return {static_cast<int16_t>(centre - half), 0, static_cast<int16_t>(centre + half - 1), static_cast<int16_t>(h * 62 / 100)};
    }

    // Key under a point of the display, -1 = none.
    int keyAt(int px, int py) const
    {
        px -= x;
        py -= y;
        if (px < 0 || py < 0 || px >= w || py >= h) return -1;
        const int count = keyCount();
        for (const bool wantBlack : {true, false})
            for (int i = 0; i < count; ++i)
                if ((kind == Keys && black(i)) == wantBlack && key(i).contains(px, py)) return i;
        return -1;
    }
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h && visible.contains(px, py); }

    uint8_t velocity(int index, int py) const
    {
        if (!velocityByPosition) return 100;
        const NoteRect r = key(index);
        const int height = r.y2 - r.y1 + 1, depth = py - y - r.y1;
        const int value = 30 + 97 * (depth < 0 ? 0 : depth) / (height > 1 ? height - 1 : 1);
        return static_cast<uint8_t>(value > 127 ? 127 : value);
    }

    // Pads: the notes of a scale from `start` upwards. Bit n of the mask = n semitones above the root.
    void fillScale(int start, uint16_t mask)
    {
        int note = start;
        for (int i = 0; i < rows * columns && i < kMaxPads; ++i, ++note)
        {
            while (note < 128 && !((mask >> ((note - start) % 12)) & 1)) ++note;
            notes[i] = note < 128 ? static_cast<uint8_t>(note) : kNoNote;
        }
    }
};

// 60 = "C4", as in the web editor.
inline void noteName(int note, char *out, size_t size)
{
    static constexpr const char *kNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    if (note < 0 || note > 127) snprintf(out, size, "-");
    else snprintf(out, size, "%s%d", kNames[note % 12], note / 12 - 1);
}

using PadName = char[12];

// General MIDI percussion, "" = none of the 16 pads from C2 on.
inline const char *drumName(int note)
{
    static constexpr const char *kNames[16] = {"Kick",  "Rimshot",   "Snare", "Clap",     "Snare 2", "Tom 1", "Closed Hat", "Tom 2",
                                               "Pedal Hat", "Tom 3", "Open Hat", "Tom 4", "Tom 5",   "Crash", "Tom 6",      "Ride"};
    return note >= 36 && note < 52 ? kNames[note - 36] : "";
}

class NotePlayer
{
public:
    using Send = void (*)(uint8_t status, uint8_t data1, uint8_t data2);
    static constexpr int kMaxFingers = 5, kMaxSurfaces = 6;
    struct Point { int16_t x, y; };

    explicit NotePlayer(Send send) : send_(send) {}

    // The areas on the display now. Fingers that are down keep their notes.
    void setSurfaces(const NoteSurface *surfaces, int count)
    {
        count_ = count < kMaxSurfaces ? count : kMaxSurfaces;
        for (int i = 0; i < count_; ++i) surfaces_[i] = surfaces[i];
    }
    int surfaceCount() const { return count_; }

    // All fingers on the panel. Returns the one that operates the other controls, -1 = none: the
    // first that went down outside the areas, until it is lifted.
    int touch(const Point *points, int count)
    {
        if (count > kMaxFingers) count = kMaxFingers;
        int owner[kMaxFingers]; // point -> finger
        for (int &o : owner) o = -1;
        bool found[kMaxFingers] = {};
        // The drivers' finger ids are not reliable: the nearest one is the same finger.
        for (;;)
        {
            int best = kMaxTravel * kMaxTravel + 1, bestFinger = -1, bestPoint = -1;
            for (int f = 0; f < kMaxFingers; ++f)
                for (int p = 0; fingers_[f].down && !found[f] && p < count; ++p)
                {
                    if (owner[p] >= 0) continue;
                    const int dx = points[p].x - fingers_[f].x, dy = points[p].y - fingers_[f].y;
                    if (dx * dx + dy * dy < best) best = dx * dx + dy * dy, bestFinger = f, bestPoint = p;
                }
            if (bestFinger < 0) break;
            owner[bestPoint] = bestFinger;
            found[bestFinger] = true;
        }
        for (int f = 0; f < kMaxFingers; ++f)
            if (fingers_[f].down && !found[f]) lift(fingers_[f]);
        int pointer = -1;
        for (int p = 0; p < count; ++p)
        {
            if (owner[p] >= 0) move(fingers_[owner[p]], points[p]);
            else
                for (int f = 0; f < kMaxFingers; ++f)
                    if (!fingers_[f].down)
                    {
                        land(fingers_[f], points[p]);
                        owner[p] = f;
                        break;
                    }
            if (owner[p] >= 0 && fingers_[owner[p]].pointer) pointer = p;
        }
        return pointer;
    }

    // A note keeps sounding until its key is touched again. Off ends the notes held that way.
    void setHold(bool on)
    {
        if (hold_ == on) return;
        hold_ = on;
        if (!on) unlatchAll();
    }
    bool hold() const { return hold_; }

    // Another preset, or Panic.
    void releaseAll()
    {
        for (Finger &finger : fingers_) end(finger);
        unlatchAll();
    }

    // Lit keys of an area, bit = key.
    uint64_t pressed(const NoteSurface &surface) const
    {
        uint64_t mask = 0;
        for (int i = 0; i < surface.keyCount(); ++i)
        {
            const int note = surface.note(i);
            if (note >= 0 && sounding(surface.channel, note, nullptr)) mask |= uint64_t{1} << i;
        }
        return mask;
    }
    int bend() const { return bend_; } // -8192..8191
    int modulation() const { return modulation_; }

private:
    static constexpr int kMaxTravel = 150; // pixels between two scans

    struct Finger
    {
        bool down = false, pointer = false;
        int16_t x = 0, y = 0, startY = 0;
        int surface = -1; // id
        NoteSurface::Kind kind = NoteSurface::Keys;
        int key = -1, note = -1;
        uint8_t channel = 0;
    };

    const NoteSurface *surface(int id) const
    {
        for (int i = 0; i < count_; ++i)
            if (surfaces_[i].id == id) return &surfaces_[i];
        return nullptr;
    }
    bool latched(int channel, int note) const { return (latched_[channel][note / 32] >> (note % 32)) & 1; }
    bool sounding(int channel, int note, const Finger *except) const
    {
        if (latched(channel, note)) return true;
        for (const Finger &finger : fingers_)
            if (&finger != except && finger.note == note && finger.channel == channel) return true;
        return false;
    }
    void on(int channel, int note, uint8_t velocity) const
    {
        send_(static_cast<uint8_t>(0x90 | channel), static_cast<uint8_t>(note), velocity);
    }
    void off(int channel, int note) const { send_(static_cast<uint8_t>(0x80 | channel), static_cast<uint8_t>(note), 0); }

    void end(Finger &finger)
    {
        if (finger.note >= 0 && !sounding(finger.channel, finger.note, &finger)) off(finger.channel, finger.note);
        finger.note = -1;
        if (finger.surface >= 0 && finger.kind == NoteSurface::Bend) setBend(finger.channel, 0);
    }

    void start(Finger &finger, const NoteSurface &area, int key)
    {
        finger.key = key;
        const int note = key >= 0 ? area.note(key) : -1;
        if (note < 0) return;
        const int channel = area.channel;
        if (area.holdable && hold_)
        {
            uint32_t &word = latched_[channel][note / 32];
            word ^= uint32_t{1} << (note % 32);
            if (latched(channel, note)) on(channel, note, area.velocity(key, finger.y));
            else if (!sounding(channel, note, nullptr)) off(channel, note);
            return;
        }
        if (sounding(channel, note, nullptr)) off(channel, note); // struck again
        on(channel, note, area.velocity(key, finger.y));
        finger.note = note;
    }

    void land(Finger &finger, Point point)
    {
        finger = {};
        finger.down = true;
        finger.x = point.x;
        finger.y = finger.startY = point.y;
        for (int i = 0; i < count_; ++i)
        {
            const NoteSurface &area = surfaces_[i];
            if (!area.contains(point.x, point.y)) continue;
            finger.surface = area.id;
            finger.channel = area.channel;
            finger.kind = area.kind;
            if (area.kind == NoteSurface::Keys || area.kind == NoteSurface::Pads) start(finger, area, area.keyAt(point.x, point.y));
            else slide(finger, area);
            return;
        }
        for (const Finger &other : fingers_)
            if (other.down && other.pointer) return;
        finger.pointer = true;
    }

    void move(Finger &finger, Point point)
    {
        finger.x = point.x;
        finger.y = point.y;
        const NoteSurface *area = finger.surface >= 0 ? surface(finger.surface) : nullptr;
        if (area == nullptr || area->kind != finger.kind) return;
        if (area->kind == NoteSurface::Bend || area->kind == NoteSurface::Mod) slide(finger, *area);
        else if (area->kind == NoteSurface::Keys && !(area->holdable && hold_))
        {
            const int key = area->keyAt(point.x, point.y);
            if (key < 0 || key == finger.key || finger.key < 0) return;
            end(finger);
            start(finger, *area, key);
        }
    }

    void lift(Finger &finger)
    {
        end(finger);
        finger.down = finger.pointer = false;
    }

    // Pitch bend counts from where the finger went down and springs back, modulation follows it.
    void slide(Finger &finger, const NoteSurface &area)
    {
        constexpr int kMargin = 12; // both ends can be reached without hitting the edge exactly
        const int height = area.h > 2 * kMargin + 1 ? area.h - 1 - 2 * kMargin : 1;
        if (area.kind == NoteSurface::Bend) setBend(area.channel, (finger.startY - finger.y) * 16384 / height);
        else
        {
            int value = (area.y + area.h - 1 - kMargin - finger.y) * 127 / height;
            value = value < 0 ? 0 : value > 127 ? 127 : value;
            if (value == modulation_) return;
            modulation_ = value;
            send_(static_cast<uint8_t>(0xB0 | area.channel), 1, static_cast<uint8_t>(value));
        }
    }
    void setBend(int channel, int value)
    {
        value = value < -8192 ? -8192 : value > 8191 ? 8191 : value;
        if (value == bend_) return;
        bend_ = value;
        const int wire = value + 8192;
        send_(static_cast<uint8_t>(0xE0 | channel), static_cast<uint8_t>(wire & 0x7F), static_cast<uint8_t>(wire >> 7));
    }

    void unlatchAll()
    {
        for (int channel = 0; channel < 16; ++channel)
            for (int word = 0; word < 4; ++word)
            {
                const uint32_t bits = latched_[channel][word];
                latched_[channel][word] = 0;
                for (int bit = 0; bits != 0 && bit < 32; ++bit)
                    if ((bits >> bit) & 1 && !sounding(channel, word * 32 + bit, nullptr)) off(channel, word * 32 + bit);
            }
    }

    Send send_;
    NoteSurface surfaces_[kMaxSurfaces];
    int count_ = 0;
    Finger fingers_[kMaxFingers];
    uint32_t latched_[16][4] = {};
    bool hold_ = false;
    int bend_ = 0, modulation_ = 0;
};
