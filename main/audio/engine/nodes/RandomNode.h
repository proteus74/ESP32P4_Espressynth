#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Stepped or gliding random CV plus a random gate, clocked by its own rate or
// by "trigger". With a length of 2-16 the steps form a loop that comes from
// the seed (so a preset always starts with the same one) and mutates by
// "change". Ports: 0 trigger, 1 reset, 2 rate, 3 smooth, 4 change,
// 5 probability; outL = value, outR = gate. The browser twin is RandomCore in
// data/static/js/modulator-cores.js.
namespace nodes::random
{

constexpr float kMinRateHz = 0.01f;
constexpr float kMaxRateHz = 50.0f;

inline uint32_t mix(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline float unit(uint32_t x) { return static_cast<float>(x >> 8) * (1.0f / 16777216.0f); }

inline float next(RandomState &s)
{
    s.rng += 0x9E3779B9u;
    return unit(mix(s.rng));
}

inline void fillLoop(RandomState &s, uint8_t voice)
{
    const uint32_t base = mix(s.seed + 1u) + voice * 0x9E3779B9u;
    for (uint32_t i = 0; i < RandomState::kMaxLength; ++i)
    {
        s.values[i] = unit(mix(base + 2u * i + 1u));
        s.gates[i] = unit(mix(base + 2u * i + 2u));
    }
}

inline float valueAt(const RandomState &s, float phase, float smooth)
{
    if (smooth <= 0.0f || phase >= smooth) return s.target;
    const float g = phase / smooth;
    return s.from + (s.target - s.from) * g * g * (3.0f - 2.0f * g);
}

inline void step(RandomState &s, float smooth, float change, float probability)
{
    s.from = valueAt(s, s.phase, smooth);
    float gate;
    if (s.length > 0)
    {
        s.position = s.position + 1 < s.length ? s.position + 1 : 0;
        if (change > 0.0f && next(s) < change)
        {
            s.values[s.position] = next(s);
            s.gates[s.position] = next(s);
        }
        s.target = s.values[s.position];
        gate = s.gates[s.position];
    }
    else
    {
        s.target = next(s);
        gate = next(s);
    }
    s.gateOn = gate < probability;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = *inst.random;
    auto unitParam = [&](int port, float volts)
    { return cv::cvToRange(portIsFed(inst, port) ? portSample(inst, port, 0) : volts, 0.0f, 1.0f, false); };
    const float smooth = unitParam(3, s.smoothCv);
    const float change = unitParam(4, s.changeCv);
    const float probability = unitParam(5, s.probabilityCv);
    const float rateCv = portIsFed(inst, 2) ? portSample(inst, 2, 0) : s.rateCv;
    if (rateCv != s.cachedRateCv)
    {
        s.cachedRateCv = rateCv;
        s.rateHz = cv::cvToRange(rateCv, kMinRateHz, kMaxRateHz, true);
    }
    const bool triggered = portIsFed(inst, 0);
    const bool resettable = portIsFed(inst, 1);
    const float increment = triggered ? s.triggerIncrement : s.rateHz * (1.0f / synth::kSampleRate);
    const float scale = s.max - s.min;

    float ignored = 0.0f;
    const bool scan = (triggered && !audioPortConstantForBlock(inst, 0, frames, ignored)) ||
                      (resettable && !audioPortConstantForBlock(inst, 1, frames, ignored));
    float inc = increment;
    size_t i = 0;
    while (i < frames)
    {
        if (i == 0 || scan)
        {
            if (resettable)
            {
                const bool high = portSample(inst, 1, i) >= cv::kGateThresholdVolts;
                if (high && !s.resetWasHigh)
                {
                    s.position = RandomState::kBeforeStart;
                    s.started = false;
                }
                s.resetWasHigh = high;
            }
            if (triggered)
            {
                const bool high = portSample(inst, 0, i) >= cv::kGateThresholdVolts;
                if (high && !s.triggerWasHigh)
                {
                    // The distance between the last two triggers is the length of this step.
                    if (s.sinceTrigger > 0) inc = s.triggerIncrement = 1.0f / static_cast<float>(s.sinceTrigger);
                    s.sinceTrigger = 0;
                    step(s, smooth, change, probability);
                    s.phase = 0.0f;
                }
                s.triggerWasHigh = high;
            }
        }
        if (!triggered && (!s.started || s.phase >= 1.0f))
        {
            step(s, smooth, change, probability);
            s.phase = s.started ? s.phase - 1.0f : 0.0f;
            s.started = true;
        }
        // Everything up to the next event is one straight line.
        size_t run = scan ? 1 : frames - i;
        const bool gate = s.gateOn && s.phase < s.gateLength;
        auto limit = [&](float phase)
        {
            const float samples = (phase - s.phase) / inc;
            if (samples < static_cast<float>(run)) run = static_cast<size_t>(samples) + 1;
        };
        if (!triggered) limit(1.0f);
        if (gate && s.gateLength < 1.0f) limit(s.gateLength);
        if (s.phase < smooth)
        {
            limit(smooth);
            if (run > 32) run = 32; // the glide is a curve
        }
        if (run > frames - i) run = frames - i;
        const float start = valueAt(s, s.phase, smooth);
        s.phase += inc * static_cast<float>(run);
        if (triggered && s.phase > 1.0f) s.phase = 1.0f;
        const float slope = (valueAt(s, s.phase, smooth) - start) / static_cast<float>(run);
        const float gateVolts = gate ? cv::kGateOnVolts : cv::kGateOffVolts;
        float *out = inst.outL + i, *gateOut = inst.outR + i;
        float volts = s.min + start * scale;
        const float voltsStep = slope * scale;
        for (size_t k = 0; k < run; ++k)
        {
            out[k] = volts;
            gateOut[k] = gateVolts;
            volts += voltsStep;
        }
        if (triggered && s.sinceTrigger < UINT32_MAX - run) s.sinceTrigger += run;
        i += run;
    }
}

inline float clampTo(float value, float lo, float hi) { return !(value > lo) ? lo : (value > hi ? hi : value); }

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr) return false;
    auto &s = *inst.random;
    if (strcmp(name, "rate") == 0) s.rateCv = value;
    else if (strcmp(name, "smooth") == 0) s.smoothCv = value;
    else if (strcmp(name, "change") == 0) s.changeCv = value;
    else if (strcmp(name, "probability") == 0) s.probabilityCv = value;
    else if (strcmp(name, "min") == 0) s.min = clampTo(value, 0.0f, cv::kMaxVolts);
    else if (strcmp(name, "max") == 0) s.max = clampTo(value, 0.0f, cv::kMaxVolts);
    else if (strcmp(name, "gateLength") == 0) s.gateLength = clampTo(value, 1.0f, 100.0f) * 0.01f;
    else if (strcmp(name, "length") == 0)
    {
        const int length = static_cast<int>(clampTo(value, 0.0f, RandomState::kMaxLength) + 0.5f);
        s.length = static_cast<uint8_t>(length < 2 ? 0 : length);
    }
    else if (strcmp(name, "seed") == 0)
    {
        s.seed = static_cast<uint32_t>(clampTo(value, 0.0f, 999999.0f));
        fillLoop(s, inst.voiceIndex);
    }
    else return false;
    return true;
}

// `entropy` starts the free-running part, which is different after every load.
inline void build(NodeInstance &inst, const WidgetParams &p, uint32_t entropy)
{
    auto &s = *inst.random;
    s.rng = entropy;
    s.rateCv = p.randomRate;
    s.smoothCv = p.randomSmooth;
    s.changeCv = p.randomChange;
    s.probabilityCv = p.randomProbability;
    setParam(inst, "min", p.randomMin);
    setParam(inst, "max", p.randomMax);
    setParam(inst, "gateLength", p.randomGateLength);
    setParam(inst, "length", p.randomLength);
    setParam(inst, "seed", p.randomSeed);
    s.from = s.target = s.values[0];
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.randomRate = presetparser::getFloat(p, "rate", 6.0f);
    out.randomSmooth = presetparser::getFloat(p, "smooth", 0.0f);
    out.randomChange = presetparser::getFloat(p, "change", 0.0f);
    out.randomProbability = presetparser::getFloat(p, "probability", 10.0f);
    out.randomMin = presetparser::getFloat(p, "min", 0.0f);
    out.randomMax = presetparser::getFloat(p, "max", 10.0f);
    out.randomGateLength = presetparser::getFloat(p, "gateLength", 50.0f);
    out.randomLength = presetparser::getFloat(p, "length", 0.0f);
    out.randomSeed = presetparser::getFloat(p, "seed", 1.0f);
    out.sharedByVoices = presetparser::getBool(p, "global", false);
}

} // namespace nodes::random
