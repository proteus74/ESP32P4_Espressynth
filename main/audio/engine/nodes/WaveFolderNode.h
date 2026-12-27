#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"

namespace nodes::wavefolder
{

inline float clampCv(float value)
{
    return value < 0.0f ? 0.0f : (value > cv::kMaxVolts ? cv::kMaxVolts : value);
}

// Triangle reflection around +/- kAudioPeakVolts. Unlike clipping this keeps
// folding for arbitrarily high Drive values without producing a DC jump.
inline float fold(float sample)
{
    constexpr float kLimit = cv::kAudioPeakVolts;
    constexpr float kPeriod = kLimit * 4.0f;
    const float shifted = sample + kLimit;
    const float phase = shifted - kPeriod * floorf(shifted * (1.0f / kPeriod));
    return kLimit - fabsf(phase - kLimit * 2.0f);
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.waveFolder;
    const Input in = inputOf(inst, 0);
    float *out = inst.outL;
    float driveCv, symmetryCv, gainCv, mixCv;
    if (settingConstantForBlock(inst, 1, s.drive, frames, driveCv) &&
        settingConstantForBlock(inst, 2, s.symmetry, frames, symmetryCv) &&
        settingConstantForBlock(inst, 3, s.gain, frames, gainCv) &&
        settingConstantForBlock(inst, 4, s.mix, frames, mixCv))
    {
        const float drive = 1.0f + clampCv(driveCv) * (7.0f * cv::kInvMaxVolts);
        const float bias = clampCv(symmetryCv) - cv::kMaxVolts * 0.5f;
        const float mix = clampCv(mixCv) * cv::kInvMaxVolts;
        const float gain = cv::vcaGain(gainCv, false);
        // Symmetry turns silence into a constant voltage.
        if (mix * gain * fold(bias) == 0.0f && portSilent(inst, 0, frames))
        {
            emitSilence(inst, frames);
            return;
        }
        for (size_t i = 0; i < frames; ++i)
        {
            const float dry = in[i];
            out[i] = (dry + (fold(dry * drive + bias) - dry) * mix) * gain;
        }
        return;
    }
    const Input drives = inputOf(inst, 1, s.drive), symmetries = inputOf(inst, 2, s.symmetry);
    const Input gains = inputOf(inst, 3, s.gain), mixes = inputOf(inst, 4, s.mix);
    auto unit = [](float volts) { return dsp::minf(dsp::maxf(volts * cv::kInvMaxVolts, 0.0f), 1.0f); };
    for (size_t i = 0; i < frames; ++i)
    {
        const float drive = 1.0f + 7.0f * unit(drives[i]);
        const float bias = unit(symmetries[i]) * cv::kMaxVolts - cv::kMaxVolts * 0.5f;
        const float dry = in[i];
        out[i] = (dry + (fold(dry * drive + bias) - dry) * unit(mixes[i])) * unit(gains[i]);
    }
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.waveFolder.drive = clampCv(p.waveFolderDrive);
    inst.waveFolder.symmetry = clampCv(p.waveFolderSymmetry);
    inst.waveFolder.gain = clampCv(p.waveFolderGain);
    inst.waveFolder.mix = clampCv(p.waveFolderMix);
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
        return false;
    if (strcmp(name, "drive") == 0) inst.waveFolder.drive = clampCv(value);
    else if (strcmp(name, "symmetry") == 0) inst.waveFolder.symmetry = clampCv(value);
    else if (strcmp(name, "gain") == 0) inst.waveFolder.gain = clampCv(value);
    else if (strcmp(name, "mix") == 0) inst.waveFolder.mix = clampCv(value);
    else return false;
    return true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.waveFolderDrive = clampCv(presetparser::getFloat(p, "drive", 0.0f));
    out.waveFolderSymmetry = clampCv(presetparser::getFloat(p, "symmetry", 5.0f));
    out.waveFolderGain = clampCv(presetparser::getFloat(p, "gain", 10.0f));
    out.waveFolderMix = clampCv(presetparser::getFloat(p, "mix", 10.0f));
}

} // namespace nodes::wavefolder
