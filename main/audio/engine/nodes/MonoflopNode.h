#pragma once

#include <cmath>
#include <cstring>
#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

namespace nodes::monoflop
{
inline float clampThreshold(float value)
{
    return std::isfinite(value) ? fminf(cv::kMaxVolts, fmaxf(0.0f, value)) : 5.0f;
}

inline float clampPulseMs(float value)
{
    return std::isfinite(value) ? fminf(60000.0f, fmaxf(1.0f, value)) : 10.0f;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.monoflop;
    const Input in = inputOf(inst, 0);
    const Input thresholds = inputOf(inst, 1, s.threshold);
    float *out = inst.outL;
    // clampThreshold() without its library calls.
    auto thresholdAt = [&](size_t i)
    {
        const float value = thresholds[i];
        return fabsf(value) < 1e30f ? dsp::minf(dsp::maxf(value, 0.0f), cv::kMaxVolts) : 5.0f;
    };
    uint32_t samplesLeft = s.samplesLeft;
    bool wasAbove = s.wasAbove;
    for (size_t i = 0; i < frames; ++i)
    {
        const bool above = in[i] > thresholdAt(i);
        // Ignore crossings during an active pulse; held-high input never repeats.
        if (above && !wasAbove && samplesLeft == 0)
            samplesLeft = static_cast<uint32_t>(ceilf(s.pulseMs * (synth::kSampleRate / 1000.0f)));
        out[i] = samplesLeft > 0 ? cv::kGateOnVolts : cv::kGateOffVolts;
        if (samplesLeft > 0) --samplesLeft;
        wasAbove = above;
    }
    s.samplesLeft = samplesLeft;
    s.wasAbove = wasAbove;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.monoflop.threshold = clampThreshold(p.monoflopThreshold);
    inst.monoflop.pulseMs = clampPulseMs(p.monoflopPulseMs);
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr) return false;
    if (strcmp(name, "threshold") == 0) inst.monoflop.threshold = clampThreshold(value);
    else if (strcmp(name, "pulseMs") == 0) inst.monoflop.pulseMs = clampPulseMs(value);
    else return false;
    return true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.monoflopThreshold = clampThreshold(presetparser::getFloat(p, "threshold", 5.0f));
    out.monoflopPulseMs = clampPulseMs(presetparser::getFloat(p, "pulseMs", 10.0f));
}
} // namespace nodes::monoflop
