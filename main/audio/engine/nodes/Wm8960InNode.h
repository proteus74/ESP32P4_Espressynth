#pragma once

#include <cstddef>

#include "../CvConventions.h"
#include "../SynthConfig.h"
#include "../NodeInstance.h"

// "External I2S-In" (External Audio widget, type "wm8960-in") - the ADC of the add-on audio chip
// as a stereo audio source ("left", "right"). SynthEngine fills wm8960InputBlock{L,R}() once
// per block, before renderBlock(), from the reader it was handed via setWm8960Input() (see
// features/audio/external_audio.hpp); render() only scales those blocks to the engine's audio
// convention (+/- kAudioPeakVolts). Input selection and gains belong to the device, not to the preset
// ("Codec controls" in the web UI); values in older presets are ignored.
namespace nodes::wm8960in
{

// Latest ADC blocks, +/-1.0 full scale. Written by SynthEngine on the render task only.
inline float inputBlockLStorage[synth::kBlockSize] = {};
inline float inputBlockRStorage[synth::kBlockSize] = {};
inline float *inputBlockL() { return inputBlockLStorage; }
inline float *inputBlockR() { return inputBlockRStorage; }

inline void render(NodeInstance &inst, size_t frames)
{
    const float *l = inputBlockL();
    const float *r = inputBlockR();
    for (size_t i = 0; i < frames; ++i)
    {
        inst.outL[i] = l[i] * cv::kAudioPeakVolts;
        inst.outR[i] = r[i] * cv::kAudioPeakVolts;
    }
}

} // namespace nodes::wm8960in
