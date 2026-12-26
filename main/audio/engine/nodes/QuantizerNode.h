#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Pulls a pitch CV onto the nearest note of a scale. Follows the input
// continuously, or samples it on rising edges once "trigger" is wired.
// Ports: 0 in, 1 trigger, 2 root, 3 scale, 4 transpose; outL = pitch,
// outR = 10 ms trigger on every new note. A wired root/scale/transpose
// overrides the widget's own setting. The browser twin is QuantizerCore in
// data/static/js/modulator-cores.js.
namespace nodes::quantizer
{

constexpr int kScaleCount = 14;
constexpr int kCustomScale = kScaleCount - 1;
constexpr uint16_t kChromatic = 0xFFF;
constexpr float kPulseSeconds = 0.010f;
// The input has to be this much closer (semitones) to another note before the output moves.
constexpr float kHysteresis = 0.1f;

// Bit n = n semitones above the root is part of the scale.
constexpr uint16_t kScaleMasks[kScaleCount - 1] = {
    kChromatic, // chromatic
    0xAB5,      // major
    0x5AD,      // minor
    0x9AD,      // harmonic minor
    0xAAD,      // melodic minor
    0x295,      // major pentatonic
    0x4A9,      // minor pentatonic
    0x4E9,      // blues
    0x6AD,      // dorian
    0x5AB,      // phrygian
    0xAD5,      // lydian
    0x6B5,      // mixolydian
    0x555,      // whole tone
};

inline float clampVolts(float v) { return !(v > 0.0f) ? 0.0f : (v > cv::kMaxVolts ? cv::kMaxVolts : v); }

inline int band(float volts, int count)
{
    const int index = static_cast<int>(clampVolts(volts) * count / cv::kMaxVolts);
    return index < count ? index : count - 1;
}

inline bool allowed(int note, int root, uint16_t mask)
{
    return (mask >> ((note - root + 120) % 12)) & 1;
}

// Nearest allowed note; on a tie the lower one. mask must not be 0.
inline int nearest(float pitch, int root, uint16_t mask)
{
    const int base = static_cast<int>(floorf(pitch));
    int lower = base, upper = base + 1;
    while (!allowed(lower, root, mask)) --lower;
    while (!allowed(upper, root, mask)) ++upper;
    return pitch - lower <= upper - pitch ? lower : upper;
}

// Continues the "new note" trigger over [from, to).
inline void writePulse(QuantizerState &s, float *out, size_t from, size_t to)
{
    size_t i = from;
    const size_t high = s.pulseLeft < to - from ? from + s.pulseLeft : to;
    s.pulseLeft -= static_cast<uint32_t>(high - from);
    for (; i < high; ++i) out[i] = cv::kGateOnVolts;
    for (; i < to; ++i) out[i] = cv::kGateOffVolts;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.quantizer;
    const int root = portIsFed(inst, 2) ? band(portSample(inst, 2, 0), 12) : s.root;
    const int scale = portIsFed(inst, 3) ? band(portSample(inst, 3, 0), kScaleCount) : s.scale;
    const int transpose = portIsFed(inst, 4)
                              ? static_cast<int>(lroundf((clampVolts(portSample(inst, 4, 0)) - 5.0f) * 4.8f))
                              : s.transpose;
    uint16_t mask = scale == kCustomScale ? s.customMask : kScaleMasks[scale];
    if ((mask & kChromatic) == 0) mask = kChromatic;
    const bool triggered = portIsFed(inst, 1);
    const float semitonesPerVolt = 12.0f * s.range * (1.0f / cv::kMaxVolts);
    // A changed scale must take effect on a resting input, but not between two triggers.
    const bool currentAllowed = s.note >= 0 && allowed(s.note, root, mask);
    const uint32_t pulseSamples = static_cast<uint32_t>(kPulseSeconds * synth::kSampleRate);

    auto update = [&](float volts, bool keep)
    {
        const float pitch = 60.0f + (clampVolts(volts) - 5.0f) * semitonesPerVolt;
        if (keep && fabsf(pitch - s.note) <= 0.5f) return;
        const int note = nearest(pitch, root, mask);
        if (note == s.note) return;
        if (keep && fabsf(pitch - s.note) - fabsf(pitch - note) < kHysteresis) return;
        if (s.note >= 0) s.pulseLeft = pulseSamples;
        s.note = note;
    };

    float constant = 0.0f, trigger = 0.0f;
    const bool still = audioPortConstantForBlock(inst, 0, frames, constant) &&
                       (!triggered || audioPortConstantForBlock(inst, 1, frames, trigger));
    if (!triggered && !still && inst.inPorts[0] != nullptr)
    {
        // Moving input: search the scale only when the input leaves the range that holds the note.
        const float *in = inst.inPorts[0];
        const float voltsPerSemitone = 1.0f / semitonesPerVolt;
        float low = 0.0f, high = 0.0f, out = 0.0f;
        auto hold = [&]
        {
            int below = s.note - 1, above = s.note + 1;
            while (!allowed(below, root, mask)) --below;
            while (!allowed(above, root, mask)) ++above;
            low = 5.0f + ((s.note + below - kHysteresis) * 0.5f - 60.0f) * voltsPerSemitone;
            high = 5.0f + ((s.note + above + kHysteresis) * 0.5f - 60.0f) * voltsPerSemitone;
            out = clampVolts(5.0f + (s.note + transpose - 60) * (1.0f / 12.0f));
        };
        update(in[0], currentAllowed);
        hold();
        float *pitchOut = inst.outL;
        size_t written = 0; // trigger output is done up to here
        size_t i = 0;
        while (i < frames)
        {
            const float lo = low, hi = high, value = out;
            for (; i < frames && in[i] > lo && in[i] < hi; ++i) pitchOut[i] = value;
            if (i == frames) break;
            const int before = s.note;
            writePulse(s, inst.outR, written, i);
            written = i;
            update(in[i], true);
            if (s.note != before) hold();
            pitchOut[i++] = out;
        }
        writePulse(s, inst.outR, written, frames);
        return;
    }
    const size_t steps = still ? 1 : frames;
    float out = 0.0f;
    for (size_t i = 0; i < steps; ++i)
    {
        if (triggered)
        {
            const bool high = portSample(inst, 1, i) >= cv::kGateThresholdVolts;
            if ((high && !s.triggerWasHigh) || s.note < 0) update(portSample(inst, 0, i), false);
            s.triggerWasHigh = high;
        }
        else
        {
            update(portSample(inst, 0, i), i > 0 || currentAllowed);
        }
        out = clampVolts(5.0f + (s.note + transpose - 60) * (1.0f / 12.0f));
        inst.outL[i] = out;
        if (still) break;
        inst.outR[i] = s.pulseLeft > 0 ? cv::kGateOnVolts : cv::kGateOffVolts;
        if (s.pulseLeft > 0) --s.pulseLeft;
    }
    if (!still) return;
    float *pitchOut = inst.outL;
    for (size_t i = 0; i < frames; ++i) pitchOut[i] = out;
    writePulse(s, inst.outR, 0, frames);
}

inline int clampInt(float value, int lo, int hi)
{
    return !(value > lo) ? lo : (value > hi ? hi : static_cast<int>(lroundf(value)));
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr) return false;
    auto &s = inst.quantizer;
    if (strcmp(name, "rootNote") == 0) s.root = static_cast<uint8_t>(clampInt(value, 0, 11));
    else if (strcmp(name, "scaleType") == 0) s.scale = static_cast<uint8_t>(clampInt(value, 0, kScaleCount - 1));
    else if (strcmp(name, "customMask") == 0) s.customMask = static_cast<uint16_t>(clampInt(value, 0, kChromatic));
    else if (strcmp(name, "semitones") == 0) s.transpose = static_cast<int8_t>(clampInt(value, -24, 24));
    else if (strcmp(name, "range") == 0) s.range = clampVolts(value);
    else return false;
    return true;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    setParam(inst, "rootNote", p.quantizerRoot);
    setParam(inst, "scaleType", p.quantizerScale);
    setParam(inst, "customMask", p.quantizerMask);
    setParam(inst, "semitones", p.quantizerSemitones);
    setParam(inst, "range", p.quantizerRange);
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.quantizerRoot = presetparser::getFloat(p, "rootNote", 0.0f);
    out.quantizerScale = presetparser::getFloat(p, "scaleType", 1.0f);
    out.quantizerMask = presetparser::getFloat(p, "customMask", 2741.0f); // major
    out.quantizerSemitones = presetparser::getFloat(p, "semitones", 0.0f);
    out.quantizerRange = presetparser::getFloat(p, "range", 10.0f);
}

} // namespace nodes::quantizer
