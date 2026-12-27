#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// The hardware-sink output widgets (AudioOut/UsbOut/Es8311Out/
// Wm8960Out/Ns4168Out) - identical shape (left/right level trim, gain, mute with
// smoothing, a SoftLimiter), only which physical sink SynthEngine reads the
// rendered block from differs. AudioOutState (value member) stays in
// NodeState.h.
namespace nodes::output
{

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    const float kSampleRate = static_cast<float>(synth::kSampleRate);
    auto &s = inst.audioOut;
    // Fixed 10ms mute-smoothing time constant (kSampleRate never changes at
    // runtime) - compute once instead of an expf() call on every single
    // block for every output sink.
    static const float muteCoeff = expf(-1.0f / (kSampleRate * 0.01f));
    const float targetGain = (inst.controlConnectedPortMask & (1u << 2)) != 0
                                 ? cv::cvToRange(inst.controlValue[2], 0.0f, 1.0f, false)
                                 : cv::cvToRange(s.gain, 0.0f, 1.0f, false);
    const bool muted = (inst.controlConnectedPortMask & (1u << 3)) != 0
                           ? inst.controlValue[3] >= cv::kGateThresholdVolts
                           : s.muted;
    const float targetMute = muted ? 0.0f : targetGain;
    // Already faded to silence (gain==0 and/or muted) AND staying there -
    // skip reading the upstream signal and running the limiter/multiply per
    // sample, using this node's own already-tracked muteSmoothed as the
    // convergence check (same pattern as Oscillator/SoundFontPlayer's
    // gain==0 fast path). Gated on THIS block's target being silent too, not
    // just the previous one, so a gain/mute change made this very block
    // still fades out through the normal per-sample path below exactly as
    // before - no click.
    constexpr float kSilentGain = 1e-4f;
    if (targetMute <= 0.0f && s.muteSmoothed <= kSilentGain)
    {
        s.peak = 0.0f;
        return emitSilence(inst, frames);
    }
    // Mute-ramp convergence stop (plan section 5, AudioOut row: "konvergierte
    // Mute-Rampe stoppen") - once muteSmoothed has settled within epsilon of
    // its target (the common steady state: unmuted and staying that way, or
    // muted and already faded - the fully-silent case above already returns
    // early), snap it there and skip the per-sample IIR update for the rest
    // of the block. Re-applying `coeff*target + (1-coeff)*target` to an
    // already-equal value is exactly target again anyway, so this is not an
    // approximation - the limiter itself still runs every sample, only the
    // mute-smoothing multiply-add is skipped.
    constexpr float kMuteConvergeEps = 1e-4f;
    const bool muteConverged = fabsf(s.muteSmoothed - targetMute) <= kMuteConvergeEps;
    if (muteConverged)
    {
        s.muteSmoothed = targetMute;
    }
    // The inputs arrive in the +/-5V audio domain (cv::kAudioPeakVolts) - rescale back to the
    // limiter's native +/-1.0 domain, so SoftLimiter/the downstream int16 PCM conversion in
    // SynthEngine.h stay completely unchanged.
    const float peakL = dsp::scaleWithPeak(inst.inPorts[0], inst.controlValue[0], s.leftLevel * cv::kInvAudioPeakVolts,
                                           inst.outL, frames);
    const float peakR = dsp::scaleWithPeak(inst.inPorts[1], inst.controlValue[1], s.rightLevel * cv::kInvAudioPeakVolts,
                                           inst.outR, frames);
    s.peak = dsp::maxf(peakL, peakR);
    if (s.peak == 0.0f) inst.silentOutputMask = ~0u;
    s.limiter.process(inst.outL, inst.outR, frames, s.peak);
    if (!muteConverged)
    {
        for (size_t i = 0; i < frames; ++i)
        {
            s.muteSmoothed = muteCoeff * s.muteSmoothed + (1.0f - muteCoeff) * targetMute;
            inst.outL[i] *= s.muteSmoothed;
            inst.outR[i] *= s.muteSmoothed;
        }
    }
    else if (targetMute != 1.0f)
    {
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] *= targetMute;
            inst.outR[i] *= targetMute;
        }
    }
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.audioOut.leftLevel = p.left;
    inst.audioOut.rightLevel = p.right;
    inst.audioOut.gain = p.gain;
    inst.audioOut.muted = p.muted;
    inst.audioOut.limiter.configure(static_cast<float>(synth::kSampleRate));
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
    {
        return false;
    }
    if (strcmp(name, "left") == 0)
    {
        inst.audioOut.leftLevel = value;
        return true;
    }
    if (strcmp(name, "right") == 0)
    {
        inst.audioOut.rightLevel = value;
        return true;
    }
    if (strcmp(name, "gain") == 0)
    {
        inst.audioOut.gain = value < 0.0f ? 0.0f : (value > 10.0f ? 10.0f : value);
        return true;
    }
    if (strcmp(name, "muted") == 0)
    {
        inst.audioOut.muted = value >= 0.5f;
        return true;
    }
    return false;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.muted = presetparser::getBool(p, "muted", false);
    out.left = presetparser::getFloat(p, "left", 1.0f);
    out.right = presetparser::getFloat(p, "right", 1.0f);
    out.gain = presetparser::getFloat(p, "gain", cv::kMaxVolts);
    if (out.gain < 0.0f) out.gain = 0.0f;
    if (out.gain > cv::kMaxVolts) out.gain = cv::kMaxVolts;
}

} // namespace nodes::output
