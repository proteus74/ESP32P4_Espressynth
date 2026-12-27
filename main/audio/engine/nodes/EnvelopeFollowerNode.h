#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../ControlStride.h"
#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

namespace nodes::envelopefollower
{

// Standard one-pole time-constant coefficient, 1 - exp(-x) with x = one sample / time: after that
// time the envelope has covered ~63% of the distance to a step input, matching every textbook
// attack/release follower. x is at most 1/44 (1 ms), where three terms are exact.
inline float coeffFromSeconds(float seconds)
{
    const float x = (1.0f / static_cast<float>(synth::kSampleRate)) / seconds;
    return x * (1.0f - x * (0.5f - x * (1.0f / 6.0f)));
}

// Recomputes coeffAttack/coeffRelease/preGain from the three CV values. Tables instead of powf():
// this runs every control-stride-th sample while one of them is modulated.
inline void recomputeCoeffs(EnvelopeFollowerState &s, float attackCv, float releaseCv, float preGainCv)
{
    s.coeffAttack = coeffFromSeconds(cv::cvToRangeLogFast(attackCv, 0.001f, 8.9657843f));   // 1..500 ms, log2(500)
    s.coeffRelease = coeffFromSeconds(cv::cvToRangeLogFast(releaseCv, 0.01f, 7.6438562f)); // 10..2000 ms, log2(200)
    s.preGain = cv::cvToRangeLogFast(preGainCv, 0.1f, 6.6438562f);                         // 0.1..10, log2(100)
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.envelopeFollower;
    if (s.envelope < 1e-8f && portSilent(inst, 0, frames))
    {
        s.envelope = 0.0f;
        emitSilence(inst, frames);
        return;
    }
    const Input in = inputOf(inst, 0);
    float *out = inst.outL;
    auto follow = [&](size_t from, size_t to)
    {
        const float attack = s.coeffAttack, release = s.coeffRelease, preGain = s.preGain;
        float envelope = s.envelope;
        for (size_t i = from; i < to; ++i)
        {
            const float distance = fabsf(in[i] * preGain) - envelope;
            envelope = dsp::minf(envelope + (distance > 0.0f ? attack : release) * distance, cv::kMaxVolts);
            out[i] = envelope;
        }
        s.envelope = envelope;
    };

    float attackCv = s.attackCv, releaseCv = s.releaseCv, preGainCv = s.preGainCv;
    // Without a cable setParam() has already delivered what a Knob says.
    constexpr synth::PortMask kParamPorts = synth::portBit(1) | synth::portBit(2) | synth::portBit(3);
    if ((inst.audioConnectedPortMask & kParamPorts) == 0 ||
        (settingConstantForBlock(inst, 1, s.attackCv, frames, attackCv) &&
         settingConstantForBlock(inst, 2, s.releaseCv, frames, releaseCv) &&
         settingConstantForBlock(inst, 3, s.preGainCv, frames, preGainCv)))
    {
        if (s.coeffsDirty || attackCv != s.usedAttackCv || releaseCv != s.usedReleaseCv || preGainCv != s.usedPreGainCv)
        {
            recomputeCoeffs(s, attackCv, releaseCv, preGainCv);
            s.usedAttackCv = attackCv;
            s.usedReleaseCv = releaseCv;
            s.usedPreGainCv = preGainCv;
            s.coeffsDirty = false;
        }
        follow(0, frames);
        return;
    }
    // Same pattern as Filter's modulated cutoff (FilterNode.h): the coefficients follow every
    // control-stride-th sample, the envelope itself every sample.
    const Input attacks = inputOf(inst, 1, s.attackCv), releases = inputOf(inst, 2, s.releaseCv);
    const Input preGains = inputOf(inst, 3, s.preGainCv);
    const size_t stride = synth::controlStride();
    for (size_t i = 0; i < frames; i += stride)
    {
        recomputeCoeffs(s, attacks[i], releases[i], preGains[i]);
        follow(i, i + stride < frames ? i + stride : frames);
    }
    s.coeffsDirty = true;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.envelopeFollower.attackCv = p.envelopeFollowerAttack;
    inst.envelopeFollower.releaseCv = p.envelopeFollowerRelease;
    inst.envelopeFollower.preGainCv = p.envelopeFollowerPreGain;
    inst.envelopeFollower.coeffsDirty = true;
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
        return false;
    auto &s = inst.envelopeFollower;
    if (strcmp(name, "attack") == 0) { s.attackCv = value; s.coeffsDirty = true; }
    else if (strcmp(name, "release") == 0) { s.releaseCv = value; s.coeffsDirty = true; }
    else if (strcmp(name, "preGain") == 0) { s.preGainCv = value; s.coeffsDirty = true; }
    else return false;
    return true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.envelopeFollowerAttack = presetparser::getFloat(p, "attack", 5.0f);
    out.envelopeFollowerRelease = presetparser::getFloat(p, "release", 5.0f);
    out.envelopeFollowerPreGain = presetparser::getFloat(p, "preGain", 5.0f);
}

} // namespace nodes::envelopefollower
