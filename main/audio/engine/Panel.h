#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Rotary encoders, push buttons and pots wired to the board ("Panel 1".."Panel 16"): everything that needs no
// hardware. Sampled by features/io/panel_manager.hpp, applied to the patch in PanelEvents.h.
namespace panel
{

constexpr int kElements = 16;
constexpr float kMax = 127.0f; // positions use the scale of a MIDI controller, with fractions

// Counts the detents of an encoder whose contacts close to GND. `pulses` = state changes per detent (4, 2 or 1).
// A bouncing contact moves back and forth between two states, which cancels out.
class Quadrature
{
public:
    // Clockwise (A closes first) is positive.
    int sample(bool a, bool b, int pulses)
    {
        const int now = (a ? 2 : 0) | (b ? 1 : 0);
        if (last_ < 0) last_ = static_cast<int8_t>(now);
        if (now == last_) return 0;
        // [before][now]; 3 -> 1 -> 0 -> 2 -> 3 is clockwise, 0 = both changed at once
        constexpr int8_t kStep[4][4] = {{0, -1, 1, 0}, {1, 0, 0, -1}, {-1, 0, 0, 1}, {0, 1, -1, 0}};
        sum_ = static_cast<int8_t>(sum_ + kStep[last_][now]);
        last_ = static_cast<int8_t>(now);
        const bool rest = pulses == 4 ? now == 3 : pulses != 2 || now == 0 || now == 3;
        if (!rest) return 0;
        const int detents = (std::abs(sum_) + pulses / 2) / pulses * (sum_ < 0 ? -1 : 1);
        sum_ = 0;
        return detents;
    }

private:
    int8_t last_ = -1, sum_ = 0;
};

// A push button: its state changes once the contact was quiet for kStable samples.
class Debounce
{
public:
    static constexpr uint8_t kStable = 10;
    bool pressed() const { return pressed_; }
    void sample(bool closed)
    {
        if (closed == pressed_) count_ = 0;
        else if (++count_ >= kStable)
        {
            pressed_ = closed;
            count_ = 0;
        }
    }

private:
    bool pressed_ = false;
    uint8_t count_ = 0;
};

// Factor for an encoder turned at this speed: slow turning is exact, fast turning gets up to 8 times as far.
inline float acceleration(float detentsPerSecond)
{
    return std::clamp(1.0f + (detentsPerSecond - 12.0f) * (7.0f / 58.0f), 1.0f, 8.0f);
}

class Accelerator
{
public:
    float factor(int detents, uint32_t nowMs)
    {
        const uint32_t elapsed = std::max<uint32_t>(nowMs - lastMs_, 1);
        const bool turned = (detents < 0) != (last_ < 0) || last_ == 0;
        last_ = detents;
        lastMs_ = nowMs;
        return turned ? 1.0f : acceleration(static_cast<float>(std::abs(detents)) * 1000.0f / static_cast<float>(elapsed));
    }

private:
    int last_ = 0;
    uint32_t lastMs_ = 0;
};

// Pot reading (0..1 of the supply) -> 0..127. The outermost 2 % at both ends count as the end stop.
inline float potPosition(float reading, float low, float high, bool invert)
{
    constexpr float kEnd = 0.02f;
    const float range = high - low;
    float x = range > 0.05f ? (reading - low) / range : reading;
    x = std::clamp((x - kEnd) / (1.0f - 2.0f * kEnd), 0.0f, 1.0f);
    return (invert ? 1.0f - x : x) * kMax;
}

// Smooths a pot. Once it rests, only a real movement wakes it up again.
class PotFilter
{
public:
    // True: position() changed.
    bool feed(float position, uint32_t nowMs)
    {
        if (smooth_ < 0.0f)
        {
            smooth_ = out_ = anchor_ = position; // where it stands after power-up is no movement
            return false;
        }
        const float step = position - smooth_;
        const bool end = position <= 0.0f || position >= kMax;
        const bool moving = moved_ && nowMs - movedMs_ < 250;
        // At rest noise has to push into one direction for a while; a quick turn gets through at once.
        smooth_ = end && std::fabs(step) < 1.0f ? position : smooth_ + step * (std::fabs(step) > 3.0f ? 0.8f : moving ? 0.3f : 0.08f);
        const float change = std::fabs(smooth_ - out_);
        if (change < (moving ? 0.15f : 0.6f) && !(end && smooth_ == position && change > 0.0f)) return false;
        out_ = smooth_;
        if (std::fabs(out_ - anchor_) >= 0.6f)
        {
            anchor_ = out_;
            movedMs_ = nowMs;
            moved_ = true;
        }
        return true;
    }
    float position() const { return out_; }
    void reset() { smooth_ = -1.0f; }

private:
    float smooth_ = -1.0f, out_ = 0.0f, anchor_ = 0.0f;
    uint32_t movedMs_ = 0;
    bool moved_ = false;
};

// Soft takeover of a pot moved from `before` to `now`: 0 = it sets the value, 1/-1 = the value is still above/below.
// Needs no memory: a value the pot has set equals its position, any other change leaves the two apart.
inline int pickup(float before, float now, float value)
{
    constexpr float kCatch = 2.0f;
    if (std::fabs(before - value) <= kCatch || std::fabs(now - value) <= kCatch || (before < value) != (now < value)) return 0;
    return value > now ? 1 : -1;
}

struct Event
{
    enum Type : uint8_t { Turn, Position, Press, Release } type;
    uint8_t element; // 0-based
    int8_t detents;  // Turn: for value lists
    float value;     // Turn: change; Position: now
    float before;    // Position: the previous one sent
};

// The Knob and Button controls of the page shown on the display, in reading order.
struct Page
{
    struct Control
    {
        char widget[24];
        uint8_t index; // without its layer
        bool button;
    };
    static constexpr uint8_t kControls = 48;
    uint8_t count = 0;
    Control controls[kControls];

    void add(const char *widget, uint8_t index, bool button)
    {
        if (count >= kControls) return;
        Control &c = controls[count++];
        std::snprintf(c.widget, sizeof(c.widget), "%s", widget);
        c.index = index;
        c.button = button;
    }
};

// What an element without an assignment of its own moves: the controls of the open page, one after the other.
struct Assignment
{
    struct Target
    {
        char widget[24] = {}; // empty = none
        uint8_t index = 0;
    };
    Target turn[kElements], press[kElements];
};

// `turnFree`/`pressFree`: elements to give out, one bit each. isBound(widget, index): the control already belongs to an element.
template <typename IsBound>
inline void assignPage(const Page &page, uint16_t turnFree, uint16_t pressFree, IsBound isBound, Assignment &out)
{
    out = {};
    int next[2] = {0, 0};
    const uint16_t free[2] = {turnFree, pressFree};
    for (uint8_t i = 0; i < page.count; ++i)
    {
        const Page::Control &control = page.controls[i];
        int &element = next[control.button];
        while (element < kElements && !(free[control.button] >> element & 1)) ++element;
        if (element >= kElements || isBound(control.widget, control.index)) continue;
        Assignment::Target &target = (control.button ? out.press : out.turn)[element++];
        std::memcpy(target.widget, control.widget, sizeof(target.widget));
        target.index = control.index;
    }
}

// Sorts drawn elements the way they are read: rows from top to bottom, each from left to right. Whatever starts above
// the middle of a row's first element belongs to that row, so that a slightly crooked layout does not matter.
struct Placed
{
    int x, y, h;
    int item;
};
inline void sortReadingOrder(Placed *placed, int count)
{
    std::sort(placed, placed + count, [](const Placed &a, const Placed &b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
    for (int first = 0; first < count;)
    {
        int end = first + 1;
        while (end < count && placed[end].y < placed[first].y + std::max(placed[first].h / 2, 1)) ++end;
        std::sort(placed + first, placed + end, [](const Placed &a, const Placed &b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
        first = end;
    }
}

} // namespace panel
