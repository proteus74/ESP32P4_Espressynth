#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Limits how fast a CV may rise and fall (portamento, soft steps, simple
// envelope). Ports: 0 in, 1 rise, 2 fall. Linear: the time is for a full 10 V
// change. Exponential: the time until 99 % of any change is done. The browser
// twin is SlewCore in data/static/js/modulator-cores.js.
namespace nodes::slew
{

constexpr float kMaxSeconds = 10.0f;

// Cubic, so the short times that matter for a glide get most of the knob.
inline float seconds(float volts)
{
    const float v = cv::cvToRange(volts, 0.0f, 1.0f, false);
    return kMaxSeconds * v * v * v;
}

// Linear: volts per sample. Exponential: share of the distance per sample.
inline float speed(float volts, bool exponential)
{
    const float samples = seconds(volts) * synth::kSampleRate;
    if (samples < 1.0f) return exponential ? 1.0f : cv::kMaxVolts;
    return exponential ? 1.0f - expf(-4.6f / samples) : cv::kMaxVolts / samples;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.slew;
    const float rise = portIsFed(inst, 1) ? portSample(inst, 1, 0) : s.riseCv;
    const float fall = s.link ? rise : (portIsFed(inst, 2) ? portSample(inst, 2, 0) : s.fallCv);
    if (rise != s.cachedRise || fall != s.cachedFall)
    {
        s.cachedRise = rise;
        s.cachedFall = fall;
        s.up = speed(rise, s.exponential);
        s.down = speed(fall, s.exponential);
    }
    if (!s.primed)
    {
        s.primed = true;
        s.current = portSample(inst, 0, 0);
    }

    float target = 0.0f;
    if (audioPortConstantForBlock(inst, 0, frames, target) && fabsf(target - s.current) < 1e-4f)
    {
        s.current = target;
        for (size_t i = 0; i < frames; ++i) inst.outL[i] = target;
        return;
    }
    // No input buffer = one value for the whole block.
    const float *in = inst.inPorts[0] != nullptr ? inst.inPorts[0] : &inst.controlValue[0];
    const size_t stride = inst.inPorts[0] != nullptr ? 1 : 0;
    float *out = inst.outL;
    const float up = s.up, down = s.down;
    float current = s.current;
    if (s.exponential)
    {
        for (size_t i = 0; i < frames; ++i)
        {
            const float distance = in[i * stride] - current;
            current += distance * (distance > 0.0f ? up : down);
            out[i] = current;
        }
    }
    else
    {
        // One tight loop each for rising, falling and following.
        size_t i = 0;
        while (i < frames)
        {
            for (; i < frames && in[i * stride] - current > up; ++i) out[i] = current += up;
            for (; i < frames && in[i * stride] - current < -down; ++i) out[i] = current -= down;
            for (; i < frames; ++i)
            {
                const float next = in[i * stride];
                if (next - current > up || next - current < -down) break;
                out[i] = current = next;
            }
        }
    }
    s.current = current;
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr) return false;
    auto &s = inst.slew;
    if (strcmp(name, "rise") == 0) s.riseCv = value;
    else if (strcmp(name, "fall") == 0) s.fallCv = value;
    else if (strcmp(name, "exponential") == 0) s.exponential = value >= 0.5f;
    else if (strcmp(name, "link") == 0) s.link = value >= 0.5f;
    else return false;
    s.cachedRise = -1.0f;
    return true;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    auto &s = inst.slew;
    s.riseCv = p.slewRise;
    s.fallCv = p.slewFall;
    s.exponential = p.slewExponential >= 0.5f;
    s.link = p.slewLink >= 0.5f;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.slewRise = presetparser::getFloat(p, "rise", 2.0f);
    out.slewFall = presetparser::getFloat(p, "fall", 2.0f);
    out.slewExponential = presetparser::getFloat(p, "exponential", 0.0f);
    out.slewLink = presetparser::getFloat(p, "link", 1.0f);
}

} // namespace nodes::slew
