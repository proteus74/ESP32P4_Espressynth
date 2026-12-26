#pragma once

#include <cstddef>
#include <cstdint>

// What the touch display shows of one sequencer or envelope widget. The render task fills it
// (SynthEngine::publishWidgetView), the display only ever sees copies: changes made by the
// browser, MIDI, a cable or a pattern switch all arrive this way.
// Copies are compared bytewise, so start from a zeroed struct.
struct WidgetView
{
    enum Kind : uint8_t { None, Grid, Steps, Envelope };
    struct Point { uint16_t x, y; }; // 0..1000

    uint32_t id; // widgetViewHash() of the widget id
    uint8_t kind;
    uint8_t pattern; // active pattern
    uint8_t steps;
    int8_t playing;  // step played last, -1 = none yet
    // Bit per step (Steps) or per movable point (Envelope) whose input has a cable.
    uint16_t wired;

    // Grid: the active pattern, cell = track * steps + step
    uint8_t tracks;
    uint8_t active[16]; // bit per cell
    uint8_t velocity[128]; // 0..255 = 0..10 V

    // Steps
    bool snapToSemitones, skipOnC0, pitchWired;
    float maxSemitones;
    float volts[16];

    // Envelope: ADSR = attack, decay, release and (level 1) sustain; else four levels and times
    bool adsr;
    float level[4]; // volts
    float time[4], timeMax[4]; // seconds
    Point point[6];
    uint8_t liveSegment;   // where the followed note is: line from point[liveSegment] to the next
    uint16_t liveProgress; // 0..1000 along that line

    static constexpr uint8_t kMaxWatched = 16;
    static constexpr int kPlateau = 82;

    int movablePoints() const { return adsr ? 3 : 4; }
    // Index into point[] of a movable one: the plateau ends in a point of its own.
    int pointIndex(int movable) const { return movable + (movable == movablePoints() - 1 ? 2 : 1); }
    Point livePoint() const
    {
        const Point &from = point[liveSegment], &to = point[liveSegment + 1];
        return {static_cast<uint16_t>(from.x + (to.x - from.x) * liveProgress / 1000),
                static_cast<uint16_t>(from.y + (to.y - from.y) * liveProgress / 1000)};
    }
    float segmentWidth() const { return static_cast<float>(1000 - kPlateau) / static_cast<float>(movablePoints()); }
    bool cellActive(size_t cell) const { return (active[cell >> 3] >> (cell & 7) & 1) != 0; }

    // Same curve as the web UI's graph: every segment has its own time scale.
    void updatePoints()
    {
        const auto unit = [](float v) { return !(v > 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v; };
        const auto set = [&](int index, float x, float volts) {
            point[index] = {static_cast<uint16_t>(x + 0.5f), static_cast<uint16_t>(unit(volts * 0.1f) * 1000 + 0.5f)};
        };
        const int segments = movablePoints();
        const float end = adsr ? 0.0f : level[3];
        set(0, 0, end);
        float x = 0;
        for (int i = 0; i < segments - 1; ++i)
        {
            x += unit(time[i] / timeMax[i]) * segmentWidth();
            set(i + 1, x, level[i]);
        }
        x += kPlateau;
        set(segments, x, level[segments - 2]);
        x += unit(time[segments - 1] / timeMax[segments - 1]) * segmentWidth();
        set(segments + 1, x, end);
        if (adsr) point[5] = point[4];
    }
};

inline uint32_t widgetViewHash(const char *id) // FNV-1a, never 0
{
    uint32_t hash = 2166136261u;
    for (; *id != '\0'; ++id) hash = (hash ^ static_cast<uint8_t>(*id)) * 16777619u;
    return hash != 0 ? hash : 1;
}
