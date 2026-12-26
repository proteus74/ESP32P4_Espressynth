#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Lorenz or Roessler attractor as a slow modulation source. One integration
// per block with a straight line in between: "rate" (orbits per second) ends
// at 20 Hz, far below the block rate. Ports: 0 reset, 1 rate, 2 chaos,
// 3 gain; outputs X, Y, Z = outL, outR and a third buffer, 0-10 V around 5 V.
// The browser twin is ChaosCore in data/static/js/modulator-cores.js.
namespace nodes::chaos
{

constexpr float kMinRateHz = 0.01f;
constexpr float kMaxRateHz = 20.0f;

inline void restart(ChaosState &s, uint8_t voice)
{
    s.p[0] = 1.0f + 0.37f * static_cast<float>(voice);
    s.p[1] = 1.0f;
    s.p[2] = s.roessler ? 0.1f : 20.0f;
}

inline void derive(const ChaosState &s, const float *p, float *d)
{
    if (s.roessler)
    {
        d[0] = -p[1] - p[2];
        d[1] = p[0] + 0.2f * p[1];
        d[2] = 0.2f + p[2] * (p[0] - s.shape);
        return;
    }
    d[0] = 10.0f * (p[1] - p[0]);
    d[1] = p[0] * (s.shape - p[2]) - p[1];
    d[2] = p[0] * p[1] - (8.0f / 3.0f) * p[2];
}

inline void integrate(ChaosState &s, float dt)
{
    float a[3], b[3], c[3], d[3], q[3];
    derive(s, s.p, a);
    for (int k = 0; k < 3; ++k) q[k] = s.p[k] + a[k] * dt * 0.5f;
    derive(s, q, b);
    for (int k = 0; k < 3; ++k) q[k] = s.p[k] + b[k] * dt * 0.5f;
    derive(s, q, c);
    for (int k = 0; k < 3; ++k) q[k] = s.p[k] + c[k] * dt;
    derive(s, q, d);
    for (int k = 0; k < 3; ++k) s.p[k] += dt * (1.0f / 6.0f) * (a[k] + 2.0f * b[k] + 2.0f * c[k] + d[k]);
}

// Centre and half width of each axis, measured over the whole "chaos" range.
inline void shapeFor(ChaosState &s, float amount)
{
    if (s.roessler)
    {
        const float c = 6.5f * amount;
        s.shape = 2.5f + c;
        s.period = 5.8f;
        s.centre[0] = 0.5f + 0.18f * c;
        s.half[0] = 4.2f + 1.8f * c;
        s.centre[1] = -0.65f - 0.25f * c;
        s.half[1] = 3.8f + 1.7f * c;
        s.centre[2] = s.half[2] = 1.6f + 3.8f * c;
        return;
    }
    const float r = 35.0f * amount - 3.0f;
    s.shape = 28.0f + r;
    s.period = 0.75f * sqrtf(28.0f / s.shape);
    s.centre[0] = s.centre[1] = 0.0f;
    s.half[0] = 19.5f + 0.37f * r;
    s.half[1] = 27.0f + 0.8f * r;
    s.centre[2] = 0.93f * (s.shape - 1.0f);
    s.half[2] = 23.5f + 0.72f * r;
}

// out[i] = start + slope * (i + 1), four samples at a time: this loop is most of the node's load.
inline void ramp(float *out, size_t frames, float start, float slope)
{
    float a = start + slope, b = a + slope, c = b + slope, d = c + slope;
    const float next = 4.0f * slope;
    size_t i = 0;
    for (; i + 4 <= frames; i += 4)
    {
        out[i] = a;
        out[i + 1] = b;
        out[i + 2] = c;
        out[i + 3] = d;
        a += next;
        b += next;
        c += next;
        d += next;
    }
    for (; i < frames; ++i) out[i] = start + slope * static_cast<float>(i + 1);
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.chaos;
    const float rateCv = portIsFed(inst, 1) ? portSample(inst, 1, 0) : s.rateCv;
    if (rateCv != s.cachedRateCv)
    {
        s.cachedRateCv = rateCv;
        s.rateHz = cv::cvToRange(rateCv, kMinRateHz, kMaxRateHz, true);
    }
    const float amount = cv::cvToRange(portIsFed(inst, 2) ? portSample(inst, 2, 0) : s.chaosCv, 0.0f, 1.0f, false);
    if (amount != s.cachedAmount)
    {
        s.cachedAmount = amount;
        shapeFor(s, amount);
    }
    const float gain = cv::cvToRange(portIsFed(inst, 3) ? portSample(inst, 3, 0) : s.gainCv, 0.0f, 5.0f, false);

    if (portIsFed(inst, 0))
    {
        for (size_t i = 0; i < frames; ++i)
        {
            const bool high = portSample(inst, 0, i) >= cv::kGateThresholdVolts;
            if (high && !s.resetWasHigh) restart(s, inst.voiceIndex);
            s.resetWasHigh = high;
            if (inst.inPorts[0] == nullptr) break;
        }
    }

    const float dt = s.rateHz * s.period * static_cast<float>(frames) * (1.0f / synth::kSampleRate);
    const int steps = 1 + static_cast<int>(dt / (s.roessler ? 0.1f : 0.02f));
    for (int k = 0; k < steps; ++k) integrate(s, dt / static_cast<float>(steps));
    if (!(fabsf(s.p[0]) + fabsf(s.p[1]) + fabsf(s.p[2]) < 1000.0f)) restart(s, inst.voiceIndex);

    float *outputs[3] = {inst.outL, inst.outR, outputPortBuffer(inst, 2)};
    for (int axis = 0; axis < 3; ++axis)
    {
        float value = (s.p[axis] - s.centre[axis]) / s.half[axis];
        value = value < -1.0f ? -1.0f : (value > 1.0f ? 1.0f : value);
        const float end = 5.0f + value * gain;
        const float slope = (end - s.last[axis]) / static_cast<float>(frames);
        const float start = s.last[axis];
        s.last[axis] = end;
        if (outputs[axis] == nullptr) continue;
        ramp(outputs[axis], frames, start, slope);
    }
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr) return false;
    auto &s = inst.chaos;
    if (strcmp(name, "rate") == 0) s.rateCv = value;
    else if (strcmp(name, "chaos") == 0) s.chaosCv = value;
    else if (strcmp(name, "gain") == 0) s.gainCv = value;
    else if (strcmp(name, "model") == 0)
    {
        const bool roessler = value >= 0.5f;
        if (roessler != s.roessler)
        {
            s.roessler = roessler;
            s.cachedAmount = -1.0f;
            restart(s, inst.voiceIndex);
        }
    }
    else return false;
    return true;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    auto &s = inst.chaos;
    s.rateCv = p.chaosRate;
    s.chaosCv = p.chaosAmount;
    s.gainCv = p.chaosGain;
    s.roessler = p.chaosModel >= 0.5f;
    restart(s, inst.voiceIndex);
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.chaosModel = presetparser::getFloat(p, "model", 0.0f);
    out.chaosRate = presetparser::getFloat(p, "rate", 5.0f);
    out.chaosAmount = presetparser::getFloat(p, "chaos", 2.0f);
    out.chaosGain = presetparser::getFloat(p, "gain", 10.0f);
    out.sharedByVoices = presetparser::getBool(p, "global", false);
}

} // namespace nodes::chaos
