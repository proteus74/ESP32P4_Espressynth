#pragma once

#include <cmath>
#include <cstring>

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

namespace nodes::combfilter
{
// Port order: audio, time, feedback, mix, polarity, damping, gain.
constexpr const char *kParams[] = {"time", "feedback", "mix", "polarity", "damping", "gain"};
constexpr float kDefaults[] = {0.5f, 5.0f, 5.0f, 0.0f, 10.0f, 10.0f};

inline float clampCv(float v)
{
    return std::isfinite(v) ? noderender::clampf(v, 0.0f, cv::kMaxVolts) : 0.0f;
}

struct CombFilterState
{
    DelayLine delay;
    float volts[6] = {0.5f, 5.0f, 5.0f, 0.0f, 10.0f, 10.0f};
    float delaySamples = 1.0f, feedback = 0.0f, mix = 0.5f, gain = 1.0f;
    float dampingCoeff = 0.0f, dampingState = 0.0f;
    float lastDamping = -1.0f, targetDampingCoeff = 0.0f;
    float smoothing = 0.0f;
    bool initialized = false;
    uint32_t quietSamples = 0; // written in a row without a sound: a full line of them stays silent
};

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = *inst.combFilter;
    const float sampleRate = static_cast<float>(synth::kSampleRate);
    float values[6];
    for (int p = 0; p < 6; ++p)
        values[p] = clampCv(portIsFed(inst, p + 1) ? portSample(inst, p + 1, 0) : s.volts[p]);
    const float delayTarget = std::fmax(1.0f, values[0] * 0.01f * sampleRate);
    const float feedbackTarget = values[1] * 0.095f * (values[3] >= 5.0f ? -1.0f : 1.0f);
    const float mixTarget = values[2] / cv::kMaxVolts;
    if (values[4] != s.lastDamping)
    {
        s.lastDamping = values[4];
        // 10V disables damping; lower voltages set a logarithmic 20Hz..20kHz cutoff.
        const float cutoff = std::fmin(20000.0f, sampleRate * 0.45f);
        s.targetDampingCoeff = values[4] >= cv::kMaxVolts ? 0.0f :
            expf(-6.283185307179586f * 20.0f * powf(cutoff / 20.0f, values[4] / cv::kMaxVolts) / sampleRate);
    }
    if (!s.initialized)
    {
        s.delaySamples = delayTarget;
        s.feedback = feedbackTarget;
        s.mix = mixTarget;
        s.gain = values[5] / cv::kMaxVolts;
        s.dampingCoeff = s.targetDampingCoeff;
        s.initialized = true;
    }
    float *const line = s.delay.data();
    const uint32_t length = s.delay.capacitySamples();
    const bool silentInput = portSilent(inst, 0, frames);
    if (silentInput && s.quietSamples >= length)
    {
        s.initialized = false; // the settings may jump, there is nothing to hear
        s.dampingState = 0.0f;
        emitSilence(inst, frames);
        return;
    }
    const Input in = inputOf(inst, 0);
    float *const out = inst.outL;
    const float smoothing = s.smoothing;
    const float maxDelay = static_cast<float>(length - 2);
    uint32_t write = s.delay.writeIndex();
    float dampingState = s.dampingState;
    float energy = 0.0f; // of everything written in this block

    // A setting has arrived when another step of its smoother would not change it any more.
    auto arrived = [smoothing](float value, float target) { return value + smoothing * (target - value) == value; };
    float gainCv = 0.0f;
    if (settingConstantForBlock(inst, 6, s.volts[5], frames, gainCv) && arrived(s.gain, clampCv(gainCv) / cv::kMaxVolts) &&
        arrived(s.delaySamples, delayTarget) && arrived(s.feedback, feedbackTarget) && arrived(s.mix, mixTarget) &&
        arrived(s.dampingCoeff, s.targetDampingCoeff))
    {
        // DelayLine's tap 0 is the preceding sample: subtract one for exact delay timing.
        const float tap = dsp::minf(dsp::maxf(s.delaySamples - 1.0f, 0.0f), maxDelay);
        const uint32_t whole = static_cast<uint32_t>(tap);
        const float fraction = tap - static_cast<float>(whole);
        const float feedback = s.feedback, damping = s.dampingCoeff;
        const float wetGain = s.mix * s.gain, dryGain = (1.0f - s.mix) * s.gain;
        uint32_t read = write + length - 1 - whole;
        if (read >= length) read -= length;
        float older = line[read == 0 ? length - 1 : read - 1]; // from now on the sample read before
        for (size_t i = 0; i < frames;)
        {
            // Up to the next end of the ring, so that no sample has to look for it.
            size_t end = i + (length - (write > read ? write : read));
            if (end > frames) end = frames;
            for (; i < end; ++i, ++write, ++read)
            {
                const float input = in[i], newer = line[read];
                const float wet = newer + (older - newer) * fraction;
                older = newer;
                dampingState = dsp::flushDenorm(wet * (1.0f - damping) + dampingState * damping);
                const float fed = dsp::flushDenorm(input + feedback * dampingState);
                line[write] = fed;
                energy += fed * fed;
                out[i] = input * dryGain + wet * wetGain;
            }
            if (write == length) write = 0;
            if (read == length) read = 0;
        }
    }
    else
    {
        const Input gains = inputOf(inst, 6, s.volts[5]);
        float delaySamples = s.delaySamples, feedback = s.feedback, mix = s.mix, gain = s.gain;
        float damping = s.dampingCoeff;
        const float dampingTarget = s.targetDampingCoeff;
        for (size_t i = 0; i < frames; ++i)
        {
            delaySamples += smoothing * (delayTarget - delaySamples);
            feedback += smoothing * (feedbackTarget - feedback);
            mix += smoothing * (mixTarget - mix);
            damping += smoothing * (dampingTarget - damping);
            const float gainVolts = dsp::minf(dsp::maxf(gains[i], 0.0f), cv::kMaxVolts);
            gain += smoothing * (gainVolts * cv::kInvMaxVolts - gain);
            const float tap = dsp::minf(dsp::maxf(delaySamples - 1.0f, 0.0f), maxDelay);
            const int32_t whole = static_cast<int32_t>(tap);
            const float fraction = tap - static_cast<float>(whole);
            uint32_t read = write + length - 1 - static_cast<uint32_t>(whole);
            if (read >= length) read -= length;
            const float input = in[i], newer = line[read], older = line[read == 0 ? length - 1 : read - 1];
            const float wet = newer + (older - newer) * fraction;
            dampingState = dsp::flushDenorm(wet * (1.0f - damping) + dampingState * damping);
            const float fed = dsp::flushDenorm(input + feedback * dampingState);
            line[write] = fed;
            if (++write == length) write = 0;
            energy += fed * fed;
            out[i] = (input * (1.0f - mix) + wet * mix) * gain;
        }
        s.delaySamples = delaySamples;
        s.feedback = feedback;
        s.mix = mix;
        s.gain = gain;
        s.dampingCoeff = damping;
    }
    s.dampingState = dampingState;
    s.delay.setWriteIndex(write);
    // Below 1e-9 V nothing of it can be heard any more, whatever the feedback adds up to.
    s.quietSamples = silentInput && energy < 1e-18f ? s.quietSamples + frames : 0;
}

inline void build(NodeInstance &inst, const WidgetParams &p, bool psram)
{
    auto &s = *inst.combFilter;
    for (int i = 0; i < 6; ++i) s.volts[i] = clampCv(p.combCv[i]);
    s.smoothing = 1.0f - expf(-1.0f / (0.005f * synth::kSampleRate));
    s.delay.initSamples(static_cast<uint32_t>(synth::kSampleRate / 10) + 2, psram);
}

inline void destroy(NodeInstance &inst)
{
    if (inst.combFilter == nullptr) return;
    inst.combFilter->delay.freeBuffer();
    heap_caps_free(inst.combFilter);
    inst.combFilter = nullptr;
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr) return false;
    for (int i = 0; i < 6; ++i)
        if (strcmp(name, kParams[i]) == 0)
        {
            inst.combFilter->volts[i] = clampCv(value);
            return true;
        }
    return false;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    for (int i = 0; i < 6; ++i)
        out.combCv[i] = clampCv(presetparser::getFloat(p, kParams[i], kDefaults[i]));
}
} // namespace nodes::combfilter

using nodes::combfilter::CombFilterState;
