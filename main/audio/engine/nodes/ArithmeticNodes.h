#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"

// Stateless per-sample CV arithmetic ops (Multiplier/Adder/Divide/Abs) plus
// FrequencyDivider (the one member of this family with actual config -
// FrequencyDividerState in NodeState.h). Grouped in one file since they're
// mechanically near-identical thin wrappers around inPorts, not because they
// share code.
namespace nodes::arithmetic
{

inline void renderMultiplier(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // allPortsConstantForBlock() covers every case where every port resolves
    // to one repeated value this block - not audio-connected at all (a
    // ControlRoute fill or a type default, see Graph::renderBlock), a
    // genuine DSP edge that happens to be unchanging (e.g. a held note), and
    // an active MIDI-glide ramp is correctly recognized as NOT constant (it
    // scans the real buffer content rather than trusting
    // audioConnectedPortMask, see its comment in NodeInstance.h - this is
    // also what fixes plan section 6 finding 1, "Glide durch CV-
    // Rechennodes", for this node). Computing the product once, in the same
    // port order the loop below uses, is bit-identical to what every sample
    // would have produced (plan section 3, P2: "Frequency Divider, Detune,
    // Adder, Multiplier, Divide und Abs propagieren diese Information").
    float values[synth::kMaxAudioInPorts] = {};
    if (allPortsConstantForBlock(inst, inst.audioInPortCount, frames, values))
    {
        float product = values[0];
        for (int p = 1; p < inst.audioInPortCount; ++p)
        {
            product *= values[p];
        }
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = product;
        }
        return;
    }
    // Input by input over the whole block, in the same order as sample by sample.
    float factor = 0.0f;
    for (int p = 0; p < inst.audioInPortCount; ++p)
    {
        if (audioPortConstantForBlock(inst, p, frames, factor) && factor == 0.0f)
        {
            emitSilence(inst, frames);
            return;
        }
    }
    float *out = inst.outL;
    for (int p = 0; p < inst.audioInPortCount; ++p)
    {
        const bool constant = audioPortConstantForBlock(inst, p, frames, factor);
        const float *in = inst.inPorts[p];
        if (p == 0)
        {
            if (!constant) memcpy(out, in, frames * sizeof(float));
            else
                for (size_t i = 0; i < frames; ++i) out[i] = factor;
        }
        else if (constant) dsp::copyScaled(out, factor, out, frames);
        else
            for (size_t i = 0; i < frames; ++i) out[i] *= in[i];
    }
}

inline void renderAdder(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // See renderMultiplier()'s comment above.
    float values[synth::kMaxAudioInPorts] = {};
    if (allPortsConstantForBlock(inst, inst.audioInPortCount, frames, values))
    {
        float sum = 0.0f;
        for (int p = 0; p < inst.audioInPortCount; ++p)
        {
            sum += values[p];
        }
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = sum;
        }
        return;
    }
    // Ramp fast path: every port that isn't block-constant (values[p]
    // wasn't filled above, allPortsConstantForBlock returned false at the
    // first such port) must instead be a tagged linear ramp for this to
    // apply - sum of ramps (and constants, inc=0) is itself a ramp, same
    // port order and same closed-form result the per-sample loop below
    // would have produced. Falls straight through to that loop if any
    // varying port lacks a tag.
    {
        float sumStart = 0.0f;
        float sumInc = 0.0f;
        bool allRampOrConstant = true;
        for (int p = 0; p < inst.audioInPortCount && allRampOrConstant; ++p)
        {
            float constantValue = 0.0f;
            if (audioPortConstantForBlock(inst, p, frames, constantValue))
            {
                sumStart += constantValue;
                continue;
            }
            const NodeInstance::RampDescriptor *r = rampForPort(inst, p);
            if (r == nullptr)
            {
                allRampOrConstant = false;
                break;
            }
            sumStart += r->start;
            sumInc += r->inc;
        }
        if (allRampOrConstant)
        {
            float acc = sumStart;
            for (size_t i = 0; i < frames; ++i)
            {
                inst.outL[i] = acc;
                acc += sumInc;
            }
            return;
        }
    }
    // Input by input over the whole block, in the same order as sample by sample.
    float *out = inst.outL;
    for (int p = 0; p < inst.audioInPortCount; ++p)
    {
        float offset = 0.0f;
        const bool constant = audioPortConstantForBlock(inst, p, frames, offset);
        if (p == 0 && !constant) memcpy(out, inst.inPorts[p], frames * sizeof(float));
        else if (p == 0)
            for (size_t i = 0; i < frames; ++i) out[i] = offset;
        else if (!constant) dsp::addScaled(inst.inPorts[p], 1.0f, out, frames);
        else if (offset != 0.0f)
            for (size_t i = 0; i < frames; ++i) out[i] += offset;
    }
}

inline void renderDivide(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // See renderMultiplier()'s comment above.
    float numerator = 0.0f;
    float denominator = 0.0f;
    const bool numeratorConstant = audioPortConstantForBlock(inst, 0, frames, numerator);
    const bool denominatorConstant = audioPortConstantForBlock(inst, 1, frames, denominator);
    if (numeratorConstant && denominatorConstant)
    {
        const float result = denominator == 0.0f ? 0.0f : numerator / denominator;
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    if (denominatorConstant)
    {
        // Numerator varies, denominator doesn't - cache its reciprocal once
        // and multiply per sample instead of dividing (plan section 5,
        // Adder/Multiplier/Divide/Abs row: "konstante Nenner beim Divide
        // durch gecachten Kehrwert behandeln"). Same "compute 1/x once,
        // multiply from then on" technique this codebase already uses
        // elsewhere without -ffast-math (see Biquad::setCoeffs()'s
        // "Reciprocal trick" comment in DspPrimitives.h) - not literally
        // bit-identical to a fresh division every sample, but an already-
        // established, deliberate tradeoff in this codebase, unlike a
        // blanket -ffast-math flag. Division-by-zero keeps the existing
        // "outputs 0, not Inf/NaN" semantics.
        if (denominator == 0.0f)
        {
            memset(inst.outL, 0, frames * sizeof(float));
            return;
        }
        const float invDenominator = 1.0f / denominator;
        // Numerator isn't block-constant (checked above) - if it's a
        // tagged ramp instead, ramp/constant-denominator is still linear.
        if (const NodeInstance::RampDescriptor *r = rampForPort(inst, 0))
        {
            float acc = r->start * invDenominator;
            const float step = r->inc * invDenominator;
            for (size_t i = 0; i < frames; ++i)
            {
                inst.outL[i] = acc;
                acc += step;
            }
            return;
        }
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = portSample(inst, 0, i) * invDenominator;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        const float n = portSample(inst, 0, i);
        const float d = portSample(inst, 1, i);
        inst.outL[i] = d == 0.0f ? 0.0f : n / d;
    }
}

inline float quantizeFrequencyDivider(float divider)
{
    constexpr float kSteps[] = {1.0f, 2.0f, 4.0f, 8.0f, 16.0f};
    float nearest = kSteps[0];
    float distance = std::fabs(divider - nearest);
    for (float step : kSteps)
    {
        const float candidateDistance = std::fabs(divider - step);
        if (candidateDistance < distance)
        {
            nearest = step;
            distance = candidateDistance;
        }
    }
    return nearest;
}

inline float frequencyDividerPitchOffset(float divider)
{
    // Exact nearest-step mapping for {1, 2, 4, 8, 16}. Besides being faster
    // than quantizeFrequencyDivider()+log2f(), this is exact: those steps
    // map to the integer 1 V/oct offsets {0, 1, 2, 3, 4}.
    if (divider <= 1.5f)
        return 0.0f;
    if (divider <= 3.0f)
        return 1.0f;
    if (divider <= 6.0f)
        return 2.0f;
    if (divider <= 12.0f)
        return 3.0f;
    return 4.0f;
}

inline float applyFrequencyDividerOffset(float inputCv, float pitchOffsetVolts)
{
    const float outputCv = inputCv - pitchOffsetVolts;
    return dsp::minf(cv::kMaxVolts, dsp::maxf(0.0f, outputCv));
}

inline float dividePitchCv(float inputCv, float divider)
{
    return applyFrequencyDividerOffset(inputCv, frequencyDividerPitchOffset(divider));
}

inline void renderFrequencyDivider(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    const bool dividerConnected = controlPortConnected(inst, 1) ||
                                  (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 1)) != 0;
    // See renderMultiplier()'s comment above - a glide on the pitch input
    // (port 0) would otherwise be reduced to its block's first sample here,
    // exactly the case the plan's Frequency Divider diagnosis (section 2)
    // singles out. dividerConnected's own branch (raw knob value vs. cached
    // pitchOffsetVolts) is preserved exactly, just evaluated once instead of
    // per sample when both ports turn out block-constant.
    float cvValue = 0.0f;
    float dividerValue = 0.0f;
    const bool cvConstant = audioPortConstantForBlock(inst, 0, frames, cvValue);
    const bool dividerConstant = audioPortConstantForBlock(inst, 1, frames, dividerValue);
    if (cvConstant && dividerConstant)
    {
        const float offset =
            dividerConnected ? frequencyDividerPitchOffset(dividerValue) : inst.frequencyDivider.pitchOffsetVolts;
        const float result = applyFrequencyDividerOffset(cvValue, offset);
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    if (dividerConstant)
    {
        const float offset =
            dividerConnected ? frequencyDividerPitchOffset(dividerValue) : inst.frequencyDivider.pitchOffsetVolts;
        const float *in = inst.inPorts[0]; // it varies, so there is a buffer
        float *out = inst.outL;
        for (size_t i = 0; i < frames; ++i) out[i] = applyFrequencyDividerOffset(in[i], offset);
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        const float offset = dividerConnected ? frequencyDividerPitchOffset(portSample(inst, 1, i))
                                               : inst.frequencyDivider.pitchOffsetVolts;
        inst.outL[i] = applyFrequencyDividerOffset(portSample(inst, 0, i), offset);
    }
}

// Logic gates: >0V on an input reads as logical 1 - deliberately NOT
// cv::kGateThresholdVolts, which is a separate, higher 5V convention used
// elsewhere for note-gate detection. Output is
// cv::kGateOnVolts/kGateOffVolts (10V/0V), so a gate's output can drive a
// trigger/gate input - or another logic gate's input - exactly like any
// other gate signal in this codebase.
inline void renderLogicAnd(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // See renderMultiplier()'s comment above.
    float values[synth::kMaxAudioInPorts] = {};
    if (allPortsConstantForBlock(inst, inst.audioInPortCount, frames, values))
    {
        bool allHigh = true;
        for (int p = 0; p < inst.audioInPortCount; ++p)
        {
            if (!(values[p] > 0.0f))
            {
                allHigh = false;
                break;
            }
        }
        const float result = allHigh ? cv::kGateOnVolts : cv::kGateOffVolts;
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        bool allHigh = true;
        for (int p = 0; p < inst.audioInPortCount; ++p)
        {
            if (!(portSample(inst, p, i) > 0.0f))
            {
                allHigh = false;
                break;
            }
        }
        inst.outL[i] = allHigh ? cv::kGateOnVolts : cv::kGateOffVolts;
    }
}

inline void renderLogicOr(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // See renderMultiplier()'s comment above.
    float values[synth::kMaxAudioInPorts] = {};
    if (allPortsConstantForBlock(inst, inst.audioInPortCount, frames, values))
    {
        bool anyHigh = false;
        for (int p = 0; p < inst.audioInPortCount; ++p)
        {
            if (values[p] > 0.0f)
            {
                anyHigh = true;
                break;
            }
        }
        const float result = anyHigh ? cv::kGateOnVolts : cv::kGateOffVolts;
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        bool anyHigh = false;
        for (int p = 0; p < inst.audioInPortCount; ++p)
        {
            if (portSample(inst, p, i) > 0.0f)
            {
                anyHigh = true;
                break;
            }
        }
        inst.outL[i] = anyHigh ? cv::kGateOnVolts : cv::kGateOffVolts;
    }
}

inline void renderLogicXor(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // Fixed 2 inputs - see renderMultiplier()'s comment above for the
    // constant-block fast path this mirrors.
    float a = 0.0f;
    float b = 0.0f;
    const bool aConstant = audioPortConstantForBlock(inst, 0, frames, a);
    const bool bConstant = audioPortConstantForBlock(inst, 1, frames, b);
    if (aConstant && bConstant)
    {
        const float result = ((a > 0.0f) != (b > 0.0f)) ? cv::kGateOnVolts : cv::kGateOffVolts;
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        const bool ai = portSample(inst, 0, i) > 0.0f;
        const bool bi = portSample(inst, 1, i) > 0.0f;
        inst.outL[i] = (ai != bi) ? cv::kGateOnVolts : cv::kGateOffVolts;
    }
}

inline void renderLogicNot(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // See renderMultiplier()'s comment above.
    float value = 0.0f;
    if (audioPortConstantForBlock(inst, 0, frames, value))
    {
        const float result = (value > 0.0f) ? cv::kGateOffVolts : cv::kGateOnVolts;
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        inst.outL[i] = (portSample(inst, 0, i) > 0.0f) ? cv::kGateOffVolts : cv::kGateOnVolts;
    }
}

inline void renderAbs(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    // See renderMultiplier()'s comment above.
    float value = 0.0f;
    if (audioPortConstantForBlock(inst, 0, frames, value))
    {
        const float result = fabsf(value);
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = result;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i)
    {
        inst.outL[i] = fabsf(portSample(inst, 0, i));
    }
}

inline void buildFrequencyDivider(NodeInstance &inst, const WidgetParams &p)
{
    inst.frequencyDivider.divider = quantizeFrequencyDivider(p.frequencyDivider);
    inst.frequencyDivider.pitchOffsetVolts = frequencyDividerPitchOffset(inst.frequencyDivider.divider);
}

inline bool setParamFrequencyDivider(NodeInstance &inst, const char *name, float value)
{
    if (name != nullptr && strcmp(name, "divider") == 0)
    {
        inst.frequencyDivider.divider = quantizeFrequencyDivider(value);
        inst.frequencyDivider.pitchOffsetVolts = frequencyDividerPitchOffset(inst.frequencyDivider.divider);
        return true;
    }
    return false;
}

inline void parsePresetFrequencyDivider(cJSON *p, WidgetParams &out)
{
    out.frequencyDivider = quantizeFrequencyDivider(presetparser::getFloat(p, "divider", 2.0f));
}

// Shared by Multiplier, Adder, and the AND/OR logic gates (all configurable
// 2-8 inputs).
inline void parsePresetMultiplierOrAdder(cJSON *p, WidgetParams &out)
{
    const int inputCount = presetparser::getInt(p, "inputCount", 2);
    out.inputCount = static_cast<uint8_t>(inputCount < 2 ? 2 : (inputCount > 8 ? 8 : inputCount));
}

} // namespace nodes::arithmetic
