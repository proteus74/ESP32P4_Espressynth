#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "esp_heap_caps.h"

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Always-stereo feedback delay line (unifies the former delay-mono/stereo/
// echo-mono/stereo widgets - "echo" was only ever "delay with feedback", so
// feedback is simply always present now). Heap-allocated per instance (see
// NodeInstance.h's pointer-member comment).
namespace nodes::delay
{

enum class DelayMode : uint8_t { Stereo, PingPong, Tape };

struct DelayState
{
    DelayLine delayL;
    DelayLine delayR;
    float delayTimeMs = 300.0f; // 0..2000
    float feedback = 0.3f;      // 0..0.95
    float mix = 0.35f;          // 0..1, equal-power crossfade (see render() below)
    // "time"/"feedback"/"mix" are real, but control-only audio-rate CV
    // ports (see PortTables.h) - *Min/*Max/*Log mirror main.js's settings
    // dialog (openEffectCvSettings/EFFECT_CV_PARAMS), only used when the
    // respective port is wired via a DSP edge (see render() below). The
    // unwired case remains the already existing direct delivery of the
    // fully mapped value via setParam().
    float timeMin = 0.0f, timeMax = 2000.0f;
    bool timeLog = false;
    float feedbackMin = 0.0f, feedbackMax = 0.95f;
    bool feedbackLog = false;
    float mixMin = 0.0f, mixMax = 1.0f;
    bool mixLog = false;
    // Cached cos/sin of the current mix angle - recomputed only when mix
    // actually changes (plan section 5, Delay row: "Sinus/Cosinus des Mix
    // nur bei Änderung berechnen"), not unconditionally every block. -1.0f
    // is outside mix's valid [0,1] range, so the very first render() call
    // always computes once regardless of the initial mix value.
    float cachedMix = -1.0f;
    float dryGain = 1.0f;
    float wetGain = 0.0f;
    bool bypass = false;
    // "delayMode": Stereo = two independent lines (the original behaviour), PingPong = the
    // mono sum enters the left line and every repeat crosses to the other side, Tape = Stereo
    // with a darker, saturating feedback path, a slow time glide and a little wow.
    DelayMode mode = DelayMode::Stereo;
    // Read tap in samples, glided per sample toward the target so a time change bends the
    // pitch instead of clicking. Negative = not started yet, snaps to the first target.
    float tapSamples = -1.0f;
    float tapeLpL = 0.0f, tapeLpR = 0.0f; // tape: one-pole low-pass in the feedback path
    uint32_t wowPhase = 0;                 // tape: 0.5 Hz wobble of the tap
    uint32_t quietSamples = 0;             // written in a row without a sound: a full line of them stays silent
};

constexpr float kMaxFeedback = 0.98f; // |feedback| above 1 grows without bound
constexpr float kTapeSaturationVolts = 7.5f;

inline float clampFeedback(float value)
{
    return noderender::clampToRange(value, -kMaxFeedback, kMaxFeedback);
}

inline DelayMode modeFromString(const char *name)
{
    if (name != nullptr && strcmp(name, "pingpong") == 0)
        return DelayMode::PingPong;
    if (name != nullptr && strcmp(name, "tape") == 0)
        return DelayMode::Tape;
    return DelayMode::Stereo;
}

// Forgets everything in the lines (Graph's non-finite recovery).
inline void resetState(NodeInstance &inst)
{
    auto &s = *inst.delay;
    s.delayL.clear();
    s.delayR.clear();
    s.tapeLpL = s.tapeLpR = 0.0f;
    s.tapSamples = -1.0f;
    s.quietSamples = 0;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    const float kSampleRate = static_cast<float>(synth::kSampleRate);
    auto &s = *inst.delay;
    // "bypass" (Port-Index 2, control-only) - same wired-CV-or-manual
    // pattern as ReverbLight's bypass (see ReverbNode.h).
    const bool bypass = (inst.controlConnectedPortMask & (1u << 2)) != 0
                            ? inst.controlValue[2] >= cv::kGateThresholdVolts
                            : s.bypass;
    if (bypass)
    {
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = portSample(inst, 0, i);
            inst.outR[i] = portSample(inst, 1, i);
        }
        s.quietSamples = 0; // the lines were not fed, what they hold is older
        return;
    }
    // "time"/"feedback"/"mix" (Port-Index 3/4/5) are real, but control-only
    // audio-rate CV ports (see PortTables.h) - read once per block (no
    // amplitude sample jump through the coefficients themselves, as with
    // Filter/ADSR). Not wired: falls back to the already existing, directly
    // via setParam() delivered fully mapped value.
    if ((inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 3)) != 0)
        s.delayTimeMs = cv::cvToRange(portSample(inst, 3, 0), s.timeMin, s.timeMax, s.timeLog);
    if ((inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 4)) != 0)
        s.feedback = cv::cvToRange(portSample(inst, 4, 0), s.feedbackMin, s.feedbackMax, s.feedbackLog);
    if ((inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 5)) != 0)
        s.mix = cv::cvToRange(portSample(inst, 5, 0), s.mixMin, s.mixMax, s.mixLog);
    // Clamped here too: the settings dialog's Min/Max and a CV can leave the safe range.
    const float feedback = clampFeedback(s.feedback);
    const float mix = clampToRange(s.mix, 0.0f, 1.0f);
    const uint32_t capacity = s.delayL.capacitySamples();
    const float maxTap = capacity > 2 ? static_cast<float>(capacity - 2) : 0.0f;
    // Whole samples, as before the glide existed: a resting delay reads without interpolation.
    float targetTap = floorf(clampToRange(s.delayTimeMs, 0.0f, 2200.0f) * 0.001f * kSampleRate);
    if (targetTap > maxTap)
        targetTap = maxTap;
    const bool tape = s.mode == DelayMode::Tape;
    if (tape)
    {
        // 0.5 Hz, +-0.2 % of the delay time; the per-sample glide below smooths the block steps.
        s.wowPhase += static_cast<uint32_t>(0.5f * 4294967296.0f / kSampleRate * static_cast<float>(frames));
        targetTap = clampToRange(targetTap * (1.0f + 0.002f * dsp::sineLookupInt(s.wowPhase)), 0.0f, maxTap);
    }
    if (s.tapSamples < 0.0f)
        s.tapSamples = targetTap;
    // Equal-power crossfade (matches esp_ae_delay_para_t's documented mix
    // behavior): dry/wet gains trace a quarter sine so the perceived
    // loudness stays constant across the whole 0..1 mix range. cosf/sinf
    // are real transcendental calls (no LUT here) - only worth paying when
    // mix actually changed since the last block, not on every block
    // regardless (the common case, since mix is rarely modulated).
    if (mix != s.cachedMix)
    {
        s.cachedMix = mix;
        s.dryGain = cosf(mix * 1.5707963267948966f);
        s.wetGain = sinf(mix * 1.5707963267948966f);
    }
    const float dryGain = s.dryGain;
    const float wetGain = s.wetGain;
    const bool pingPong = s.mode == DelayMode::PingPong;

    const bool silentInput = portSilent(inst, 0, frames) && portSilent(inst, 1, frames);
    if (silentInput && s.quietSamples >= capacity)
    {
        s.tapSamples = targetTap; // nothing in the lines that could bend
        s.tapeLpL = s.tapeLpR = 0.0f;
        emitSilence(inst, frames);
        return;
    }

    const Input inL = inputOf(inst, 0), inR = inputOf(inst, 1);
    float *const outL = inst.outL, *const outR = inst.outR;
    // Both lines have the same length and are written in step: one position for the two.
    float *const lineL = s.delayL.data(), *const lineR = s.delayR.data();
    if (lineL == nullptr || lineR == nullptr || s.delayR.capacitySamples() != capacity) // out of memory
    {
        for (size_t i = 0; i < frames; ++i)
        {
            outL[i] = inL[i] * dryGain;
            outR[i] = inR[i] * dryGain;
        }
        return;
    }
    uint32_t write = s.delayL.writeIndex();
    float energy = 0.0f; // of everything written in this block

    if (!tape && s.tapSamples == targetTap)
    {
        // Resting time: the original integer tap, no interpolation.
        uint32_t read = write + capacity - 1 - static_cast<uint32_t>(targetTap);
        if (read >= capacity) read -= capacity;
        for (size_t i = 0; i < frames;)
        {
            // Up to the next end of the ring, so that no sample has to look for it.
            size_t end = i + (capacity - (write > read ? write : read));
            if (end > frames) end = frames;
            for (; i < end; ++i, ++write, ++read)
            {
                const float xl = inL[i], xr = inR[i];
                const float dl = lineL[read], dr = lineR[read];
                const float toL = dsp::flushDenorm(pingPong ? 0.5f * (xl + xr) + dr * feedback : xl + dl * feedback);
                const float toR = dsp::flushDenorm(pingPong ? dl * feedback : xr + dr * feedback);
                lineL[write] = toL;
                lineR[write] = toR;
                energy += toL * toL + toR * toR;
                outL[i] = xl * dryGain + dl * wetGain;
                outR[i] = xr * dryGain + dr * wetGain;
            }
            if (write == capacity) write = 0;
            if (read == capacity) read = 0;
        }
    }
    else
    {
        // Time in motion (or tape): glide the tap and read between samples.
        // 1 - exp(-1 / (tau * 44100)): 30 ms normally, 120 ms on tape.
        const float glide = tape ? 0.000189f : 0.000756f;
        constexpr float kTapeLpCoeff = 0.348f; // 1 - exp(-2 pi 3000 / 44100): 3 kHz low-pass
        constexpr float kInvSaturation = 1.0f / kTapeSaturationVolts;
        float tap = s.tapSamples, lpL = s.tapeLpL, lpR = s.tapeLpR;
        for (size_t i = 0; i < frames; ++i)
        {
            tap += (targetTap - tap) * glide;
            // tap is within 0..capacity - 2, tap 0 is the sample before this one.
            const uint32_t whole = static_cast<uint32_t>(static_cast<int32_t>(tap));
            const float fraction = tap - static_cast<float>(static_cast<int32_t>(whole));
            uint32_t newer = write + capacity - 1 - whole;
            if (newer >= capacity) newer -= capacity;
            const uint32_t older = newer == 0 ? capacity - 1 : newer - 1;
            const float xl = inL[i], xr = inR[i];
            const float dl = lineL[newer] + (lineL[older] - lineL[newer]) * fraction;
            const float dr = lineR[newer] + (lineR[older] - lineR[newer]) * fraction;
            float toL, toR;
            if (tape)
            {
                lpL += kTapeLpCoeff * (dl - lpL);
                lpR += kTapeLpCoeff * (dr - lpR);
                toL = kTapeSaturationVolts * dsp::tanhLookup((xl + lpL * feedback) * kInvSaturation);
                toR = kTapeSaturationVolts * dsp::tanhLookup((xr + lpR * feedback) * kInvSaturation);
            }
            else if (pingPong)
            {
                toL = 0.5f * (xl + xr) + dr * feedback;
                toR = dl * feedback;
            }
            else
            {
                toL = xl + dl * feedback;
                toR = xr + dr * feedback;
            }
            toL = dsp::flushDenorm(toL);
            toR = dsp::flushDenorm(toR);
            lineL[write] = toL;
            lineR[write] = toR;
            if (++write == capacity) write = 0;
            energy += toL * toL + toR * toR;
            outL[i] = xl * dryGain + dl * wetGain;
            outR[i] = xr * dryGain + dr * wetGain;
        }
        // Close enough: land on the whole sample, so the next block takes the plain path again.
        s.tapSamples = fabsf(targetTap - tap) < 0.01f ? targetTap : tap;
        s.tapeLpL = dsp::flushDenorm(lpL);
        s.tapeLpR = dsp::flushDenorm(lpR);
    }
    s.delayL.setWriteIndex(write);
    s.delayR.setWriteIndex(write);
    // Below 1e-9 V nothing of it can be heard any more, whatever the feedback adds up to.
    s.quietSamples = silentInput && energy < 1e-18f ? s.quietSamples + frames : 0;
}

inline void build(NodeInstance &inst, const WidgetParams &p, bool psram)
{
    inst.delay->delayTimeMs = p.delayTimeMs;
    inst.delay->feedback = p.delayFeedback;
    inst.delay->mix = p.delayMix;
    inst.delay->timeMin = p.timeMin;
    inst.delay->timeMax = p.timeMax;
    inst.delay->timeLog = p.timeLog;
    inst.delay->feedbackMin = p.feedbackMin;
    inst.delay->feedbackMax = p.feedbackMax;
    inst.delay->feedbackLog = p.feedbackLog;
    inst.delay->mixMin = p.mixMin;
    inst.delay->mixMax = p.mixMax;
    inst.delay->mixLog = p.mixLog;
    inst.delay->bypass = p.delayBypass;
    inst.delay->mode = static_cast<DelayMode>(p.delayMode);
    // 2.2s buffer covers the 0-2000ms UI range with headroom.
    inst.delay->delayL.init(2.2f, static_cast<float>(synth::kSampleRate), psram);
    inst.delay->delayR.init(2.2f, static_cast<float>(synth::kSampleRate), psram);
}

inline void destroy(NodeInstance &inst)
{
    if (inst.delay != nullptr)
    {
        inst.delay->delayL.freeBuffer();
        inst.delay->delayR.freeBuffer();
        heap_caps_free(inst.delay);
        inst.delay = nullptr;
    }
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
    {
        return false;
    }
    if (strcmp(name, "delayTimeMs") == 0)
    {
        inst.delay->delayTimeMs = noderender::clampToRange(value, 0.0f, 2200.0f);
        return true;
    }
    if (strcmp(name, "feedback") == 0)
    {
        inst.delay->feedback = clampFeedback(value);
        return true;
    }
    if (strcmp(name, "mix") == 0)
    {
        inst.delay->mix = noderender::clampToRange(value, 0.0f, 1.0f);
        return true;
    }
    if (strcmp(name, "timeMin") == 0) { inst.delay->timeMin = value; return true; }
    if (strcmp(name, "timeMax") == 0) { inst.delay->timeMax = value; return true; }
    if (strcmp(name, "feedbackMin") == 0) { inst.delay->feedbackMin = value; return true; }
    if (strcmp(name, "feedbackMax") == 0) { inst.delay->feedbackMax = value; return true; }
    if (strcmp(name, "mixMin") == 0) { inst.delay->mixMin = value; return true; }
    if (strcmp(name, "mixMax") == 0) { inst.delay->mixMax = value; return true; }
    if (strcmp(name, "bypass") == 0) { inst.delay->bypass = value >= 0.5f; return true; }
    // "timeCurve"/"feedbackCurve"/"mixCurve" are strings, see Graph.cpp's
    // applyLiveParams.
    return false;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.delayTimeMs = presetparser::getFloat(p, "delayTimeMs", 300.0f);
    out.delayFeedback = presetparser::getFloat(p, "feedback", 0.3f);
    out.delayMix = presetparser::getFloat(p, "mix", 0.35f);
    out.timeMin = presetparser::getFloat(p, "timeMin", 0.0f);
    out.timeMax = presetparser::getFloat(p, "timeMax", 2000.0f);
    out.timeLog = strcmp(presetparser::getString(p, "timeCurve", "linear"), "log") == 0;
    out.feedbackMin = presetparser::getFloat(p, "feedbackMin", 0.0f);
    out.feedbackMax = presetparser::getFloat(p, "feedbackMax", 0.95f);
    out.feedbackLog = strcmp(presetparser::getString(p, "feedbackCurve", "linear"), "log") == 0;
    out.mixMin = presetparser::getFloat(p, "mixMin", 0.0f);
    out.mixMax = presetparser::getFloat(p, "mixMax", 1.0f);
    out.mixLog = strcmp(presetparser::getString(p, "mixCurve", "linear"), "log") == 0;
    out.delayBypass = presetparser::getBool(p, "bypass", false);
    out.delayMode = static_cast<uint8_t>(modeFromString(presetparser::getString(p, "delayMode", "stereo")));
}

} // namespace nodes::delay

using nodes::delay::DelayState;
