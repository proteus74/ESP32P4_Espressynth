#pragma once

#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"

// Equal-power stereo panner: single audio input, one CV input ("pan",
// 0-10V, center 5V = hard center) split to two outputs (out1/out2).
// Uses the shared quarter-cycle sine LUT (dsp::sineLookup) for the
// sin/cos pan law, same technique as the biquad coefficients in
// DspPrimitives.h - avoids sinf/cosf on this per-sample hot path.
// PanState itself lives in NodeState.h (in NodeInstance's inline union).
namespace nodes::pan
{

inline float clampCv(float value)
{
    return value < 0.0f ? 0.0f : (value > cv::kMaxVolts ? cv::kMaxVolts : value);
}

inline bool portFed(const NodeInstance &inst, uint8_t port)
{
    return noderender::controlPortConnected(inst, port) ||
           (inst.audioConnectedPortMask & synth::portBit(port)) != 0;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.pan;
    const bool panFed = portFed(inst, 1);
    const float *in = inst.inPorts[0];
    const float inScalar = inst.controlValue[0];
    if (!panFed)
    {
        // Static pan: both sine lookups are block-constant.
        const float phase = (clampCv(s.pan) * cv::kInvMaxVolts) * 0.25f;
        const float gain2 = dsp::sineLookup(phase);
        const float gain1 = dsp::sineLookup(phase + 0.25f);
        for (size_t i = 0; i < frames; ++i)
        {
            const float dry = in != nullptr ? in[i] : inScalar;
            inst.outL[i] = dry * gain1;
            inst.outR[i] = dry * gain2;
        }
        return;
    }
    const Input pans = inputOf(inst, 1), dry = inputOf(inst, 0);
    float *left = inst.outL, *right = inst.outR;
    // A quarter turn: the sine starts at the table's first entry, the cosine a quarter later, and
    // neither can run over the end.
    constexpr size_t kQuarter = synth::kSineLutSize / 4;
    for (size_t i = 0; i < frames; ++i)
    {
        const float position =
            dsp::minf(dsp::maxf(pans[i], 0.0f), cv::kMaxVolts) * (cv::kInvMaxVolts * static_cast<float>(kQuarter));
        const int32_t index = static_cast<int32_t>(position);
        const float fraction = position - static_cast<float>(index);
        const float *sine = dsp::sineLutTable + index;
        const float gain2 = sine[0] + (sine[1] - sine[0]) * fraction;
        const float gain1 = sine[kQuarter] + (sine[kQuarter + 1] - sine[kQuarter]) * fraction;
        const float x = dry[i];
        left[i] = x * gain1;
        right[i] = x * gain2;
    }
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.pan.pan = clampCv(p.panCv);
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
        return false;
    if (strcmp(name, "pan") == 0) inst.pan.pan = clampCv(value);
    else return false;
    return true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.panCv = clampCv(presetparser::getFloat(p, "pan", 5.0f));
}

} // namespace nodes::pan
