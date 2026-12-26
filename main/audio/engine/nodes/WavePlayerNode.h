#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Per-voice one-shot WAV sample playback. WavePlayerState (value member,
// see NodeState.h) points into a widget-owned buffer decoded ONCE at graph-
// build time - see GraphBuilder.cpp's initWavePlayer(), which stays there
// (not here) since it needs Graph& for the per-widget WaveSampleCache, a
// shape distinct from every other node's (NodeInstance&, WidgetParams&)
// build step.
namespace nodes::waveplayer
{

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    const float kSampleRate = static_cast<float>(synth::kSampleRate);
    auto &s = inst.wavePlayer;
    const bool gateNow = portSample(inst, 2, 0) > cv::kGateThresholdVolts;
    if (gateNow && !s.gatePrev)
    {
        s.index = 0;
        s.frac = 0.0f;
        s.playing = (s.sampleData != nullptr && s.frameCount > 1);
        s.fadeGain = 1.0f;
    }
    s.gatePrev = gateNow;

    if (!s.playing)
    {
        memset(inst.outL, 0, frames * sizeof(float));
        memset(inst.outR, 0, frames * sizeof(float));
        return;
    }

    // Capped at 8 octaves up, like the Sampler: keeps index/fraction in range for any CV.
    const float ratio = clampToRange(
        dsp::pow2Lookup((portSample(inst, 1, 0) - static_cast<float>(s.rootNoteMidi)) / 12.0f), 0.0f, 256.0f);
    const bool ampConnected = controlPortConnected(inst, 0) ||
                              (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 0)) != 0;
    // "gain" (Port-Index 3) - real audio-rate port, same cv::vcaGain
    // convention/smoothing as Oscillator's/SoundFontPlayer's "gain" (see
    // WavePlayerState::gainCv).
    const bool gainFed = (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 3)) != 0;
    const float gainTarget = cv::vcaGain(s.gainCv, false);
    const uint32_t lastFrame = s.frameCount - 1;
    // 20ms linear release fade - see WavePlayerState::fadeGain.
    const float fadeStep = 1.0f / (0.02f * kSampleRate);

    size_t i = 0;
    for (; i < frames; ++i)
    {
        if (gateNow)
        {
            s.fadeGain = 1.0f;
        }
        else if (s.fadeGain > 0.0f)
        {
            s.fadeGain -= fadeStep;
            if (s.fadeGain <= 0.0f)
            {
                s.fadeGain = 0.0f;
                // Release fully faded out - stop reading sample data instead
                // of continuing until the file's natural end (plan: "Nach
                // Gate-off und vollständig abgeklungenem 20-ms-Fade
                // playing=false setzen; derzeit laufen Sample-Lesezugriffe
                // bis Dateiende weiter"). This sample's amp below still
                // computes to exactly 0 from the just-updated fadeGain, so
                // playback ends silently, not abruptly.
                s.playing = false;
            }
        }

        const uint32_t idx0 = s.index;
        const float frac = s.frac;
        const uint32_t idx1 = idx0 + 1 > lastFrame ? lastFrame : idx0 + 1;
        const float l0 = s.sampleData[idx0 * 2] / 32768.0f;
        const float l1 = s.sampleData[idx1 * 2] / 32768.0f;
        const float r0 = s.sampleData[idx0 * 2 + 1] / 32768.0f;
        const float r1 = s.sampleData[idx1 * 2 + 1] / 32768.0f;
        // Amplitude unconnected plays back at full volume (1.0) - unlike
        // Oscillator's "unconnected = silence" convention, a bare sample
        // player should sound at all without needing a Const(1) wired in
        // just to hear it. When connected it is a 0-10 V CV like every other
        // amplitude input (cv::vcaGain, 10 V = full level), NOT added to a
        // fixed baseline: an ADSR wired here fades from true silence.
        // fadeGain multiplies on top either way, so gate-off never clicks.
        const float gainMul = gainFed ? cv::vcaGain(portSample(inst, 3, i), false) : s.gainSmooth.process(gainTarget);
        const float amp = (ampConnected ? cv::vcaGain(portSample(inst, 0, i), false) : 1.0f) * s.fadeGain * gainMul *
                          cv::kAudioPeakVolts;
        inst.outL[i] = (l0 + (l1 - l0) * frac) * amp;
        inst.outR[i] = (r0 + (r1 - r0) * frac) * amp;

        // Whole frames and fraction apart: one float loses sub-frame precision after ~3 s,
        // which detunes long samples.
        s.frac += ratio;
        const uint32_t step = static_cast<uint32_t>(s.frac);
        s.index += step;
        s.frac -= static_cast<float>(step);
        if (s.index >= lastFrame)
        {
            s.playing = false; // one-shot: stop at end, no loop, no retrigger until next gate edge
        }

        if (!s.playing)
        {
            // Whether playback just hit the file's natural end or the
            // release fade just fully decayed above - the remainder of this
            // block is silence. Zero it contiguously instead of falling
            // through the per-sample branch (sample reads, interpolation,
            // amp multiply) for every remaining frame (plan: "Restblock beim
            // Ende zusammenhängend nullen").
            ++i;
            if (i < frames)
            {
                memset(inst.outL + i, 0, (frames - i) * sizeof(float));
                memset(inst.outR + i, 0, (frames - i) * sizeof(float));
            }
            return;
        }
    }
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    snprintf(out.sampleFile, sizeof(out.sampleFile), "%s", presetparser::getString(p, "sampleFile", ""));
    out.rootNoteMidi = presetparser::getInt(p, "rootNoteMidi", 60);
    out.gain = presetparser::getFloat(p, "gain", 10.0f);
}

} // namespace nodes::waveplayer
