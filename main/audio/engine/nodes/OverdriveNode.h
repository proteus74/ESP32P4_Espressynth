#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Overdrive / Distortion: drive -> bias -> 2x oversampled waveshaper ->
// DC blocker -> one-pole tone low-pass -> auto-level -> dry/wet mix -> gain.
// Auto-level matches the wet signal's RMS to the input's, so Drive changes
// only the amount of distortion, never the loudness. Each mode has its own
// circuit flavour so they stay distinct at high drive (where any clipper
// alone converges to a square wave). Must match the "overdrive" processor in
// static/js/overdrive-core.js 1:1.
namespace nodes::overdrive
{

enum Mode : int
{
    Soft = 0, // Tube-Screamer style: clip only the >720 Hz part, add the clean signal back
    Hard = 1, // full-band hard clip (distortion)
    Tube = 2, // strongly asymmetric -> even harmonics
    Fuzz = 3, // near-square exponential saturation
};

inline float clampCv(float value)
{
    return value < 0.0f ? 0.0f : (value > cv::kMaxVolts ? cv::kMaxVolts : value);
}

// 0-10V stepped into four 2.5V bands.
inline int modeIndex(float modeCv)
{
    const int idx = static_cast<int>(clampCv(modeCv) * 0.4f);
    return idx > 3 ? 3 : idx;
}

// The shaper as a fraction: the mean of two of them needs one division instead of two.
struct Fraction
{
    float n, d;
};

// Rational tanh approximation (fastTanh-style): smooth knee,
// reaches +/-1 with zero slope at |x| = 3.
inline Fraction softClip(float x)
{
    x = dsp::minf(dsp::maxf(x, -3.0f), 3.0f);
    const float x2 = x * x;
    return {x * (27.0f + x2), 27.0f + 9.0f * x2};
}

inline Fraction tubeClip(float x)
{
    // Positive half compresses very gradually, negative half limits at -0.5.
    if (x >= 0.0f)
    {
        x = dsp::minf(x, 1e9f); // the product of two denominators must fit into a float
        return {x, 1.0f + x};
    }
    const Fraction half = softClip(2.0f * x);
    return {0.5f * half.n, half.d};
}

inline float fuzzClip(float x)
{
    // exp(-4|x|) as 2^(-4*log2(e)*|x|) from the shared LUT: no libm call per sample.
    return copysignf(1.0f - dsp::pow2Lookup(-5.7707802f * fabsf(x)), x);
}

inline float mean(Fraction a, Fraction b) { return 0.5f * (a.n * b.d + b.n * a.d) / (a.d * b.d); }

// chisle: 2x oversampling via linear-interpolated midpoint + 2-tap
// average decimation; swap for a halfband FIR if aliasing is audible.
inline float shapeOversampled(int mode, float previous, float x)
{
    const float middle = 0.5f * (previous + x);
    switch (mode)
    {
    case Hard:
        return 0.5f * (dsp::minf(dsp::maxf(middle, -1.0f), 1.0f) + dsp::minf(dsp::maxf(x, -1.0f), 1.0f));
    case Tube:
        return mean(tubeClip(middle), tubeClip(x));
    case Fuzz:
        return 0.5f * (fuzzClip(middle) + fuzzClip(x));
    default:
        return mean(softClip(middle), softClip(x));
    }
}

inline float onePoleCoeff(float hz)
{
    // exp(-w) as 2^(-w*log2(e)) from the shared LUT - runs per sample while Tone is modulated.
    return 1.0f - dsp::pow2Lookup(-2.0f * 3.14159265f * 1.4426950f * hz / static_cast<float>(synth::kSampleRate));
}

// What one sample needs of the six controls.
struct Controls
{
    int mode;
    float drive, toneCoeff, bias, mix, gain;
};

inline Controls controlsFrom(OverdriveState &s, int mode, float driveCv, float toneCv, float biasCv, float mixCv,
                             float gainCv)
{
    driveCv = clampCv(driveCv);
    toneCv = clampCv(toneCv);
    if (driveCv != s.cachedDriveCv)
    {
        s.cachedDriveCv = driveCv;
        s.driveFactor = cv::cvToRangeLogFast(driveCv, 1.0f, 6.6438562f); // 1..100 (0..40 dB), log2(100)
    }
    if (toneCv != s.cachedToneCv)
    {
        s.cachedToneCv = toneCv;
        s.toneCoeff = onePoleCoeff(cv::cvToRangeLogFast(toneCv, 500.0f, 4.5849625f)); // 500..12000 Hz, log2(24)
    }
    // Tube/Fuzz carry a built-in offset for their even-harmonic, pulse-like character.
    const float modeBias = mode == Tube ? 0.3f : (mode == Fuzz ? 0.6f : 0.0f);
    return {mode,
            s.driveFactor,
            s.toneCoeff,
            (clampCv(biasCv) - cv::kMaxVolts * 0.5f) * 0.1f + modeBias,
            clampCv(mixCv) * cv::kInvMaxVolts,
            cv::vcaGain(gainCv, false)};
}

// controlsAt(i) returns the Controls of sample i.
template <typename ControlsAt>
inline void process(OverdriveState &state, noderender::Input in, float *out, size_t frames, ControlsAt controlsAt)
{
    // ~10 Hz DC blocker - removes the offset Bias/Tube add before the shaper.
    constexpr float kDcR = 1.0f - 2.0f * 3.14159265f * 10.0f / static_cast<float>(synth::kSampleRate);
    static const float kPreCoeff = onePoleCoeff(720.0f);
    // ~50 ms RMS window for auto-level; kLevelEps keeps silence at unity ratio.
    static const float kLevelCoeff = 1.0f - expf(-1.0f / (0.05f * static_cast<float>(synth::kSampleRate)));
    constexpr float kLevelEps = 1e-6f;
    constexpr float kMaxLevelGain = 4.0f;
    const float preCoeff = kPreCoeff, levelCoeff = kLevelCoeff;

    OverdriveState s = state; // a local copy: its memory stays in registers
    for (size_t i = 0; i < frames; ++i)
    {
        const Controls c = controlsAt(i);
        const float dry = in[i];
        const float xn = dry * cv::kInvAudioPeakVolts;
        s.preLp += preCoeff * (xn - s.preLp);
        s.inPow += levelCoeff * (xn * xn - s.inPow);
        float x = c.mode == Soft ? xn - s.preLp : xn;
        // Bias is applied before Drive and scaled by the input's peak estimate,
        // so it shifts the zero crossings (pulse width) at any input level and
        // any drive - a post-drive offset would vanish once the shaper squares
        // the wave and the DC blocker re-centres it.
        if (c.bias != 0.0f) x += c.bias * sqrtf(2.0f * s.inPow);
        x *= c.drive;
        float shaped = shapeOversampled(c.mode, s.prevIn, x);
        s.prevIn = x;
        if (c.mode == Soft)
            shaped += xn;

        s.dcY1 = shaped - s.dcX1 + kDcR * s.dcY1;
        s.dcX1 = shaped;
        s.toneZ1 += c.toneCoeff * (s.dcY1 - s.toneZ1);

        s.wetPow += levelCoeff * (s.toneZ1 * s.toneZ1 - s.wetPow);
        const float level = dsp::minf(sqrtf((s.inPow + kLevelEps) / (s.wetPow + kLevelEps)), kMaxLevelGain);
        const float wet = s.toneZ1 * level * cv::kAudioPeakVolts;
        out[i] = (dry + (wet - dry) * c.mix) * c.gain;
    }
    state.prevIn = s.prevIn;
    state.preLp = s.preLp;
    state.dcX1 = s.dcX1;
    state.dcY1 = s.dcY1;
    state.toneZ1 = s.toneZ1;
    state.inPow = s.inPow;
    state.wetPow = s.wetPow;
}

// One loop per mode, so that the choice is not made for every sample.
// controlsAt(i, mode) returns the Controls of sample i.
template <typename ControlsAt>
inline void processMode(int mode, OverdriveState &s, noderender::Input in, float *out, size_t frames, ControlsAt controlsAt)
{
    auto run = [&](auto kMode)
    {
        process(s, in, out, frames,
                [&](size_t i)
                {
                    Controls c = controlsAt(i, decltype(kMode)::value);
                    c.mode = decltype(kMode)::value;
                    return c;
                });
    };
    switch (mode)
    {
    case Hard: run(std::integral_constant<int, Hard>()); break;
    case Tube: run(std::integral_constant<int, Tube>()); break;
    case Fuzz: run(std::integral_constant<int, Fuzz>()); break;
    default: run(std::integral_constant<int, Soft>()); break;
    }
}

// Nothing left that a silent input could still turn into sound (more than 140 dB below 5 V).
inline bool decayed(const OverdriveState &s)
{
    constexpr float kQuiet = 1e-8f;
    return s.inPow < 1e-18f && fabsf(s.prevIn) < kQuiet && fabsf(s.dcX1) < kQuiet && fabsf(s.dcY1) < kQuiet &&
           fabsf(s.toneZ1) < kQuiet;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    auto &s = inst.overdrive;
    if (decayed(s) && portSilent(inst, 0, frames))
    {
        emitSilence(inst, frames);
        return;
    }
    const Input in = inputOf(inst, 0);
    float mode, drive, tone, bias, mix, gain;
    const bool modeConstant = settingConstantForBlock(inst, 1, s.mode, frames, mode);
    if (modeConstant && settingConstantForBlock(inst, 2, s.drive, frames, drive) &&
        settingConstantForBlock(inst, 3, s.tone, frames, tone) && settingConstantForBlock(inst, 4, s.bias, frames, bias) &&
        settingConstantForBlock(inst, 5, s.mix, frames, mix) && settingConstantForBlock(inst, 6, s.gain, frames, gain))
    {
        const Controls controls = controlsFrom(s, modeIndex(mode), drive, tone, bias, mix, gain);
        processMode(controls.mode, s, in, inst.outL, frames, [&controls](size_t, int) { return controls; });
        return;
    }
    const Input driveCv = inputOf(inst, 2, s.drive), toneCv = inputOf(inst, 3, s.tone), biasCv = inputOf(inst, 4, s.bias);
    const Input mixCv = inputOf(inst, 5, s.mix), gainCv = inputOf(inst, 6, s.gain);
    auto controlsAt = [&](size_t i, int m) { return controlsFrom(s, m, driveCv[i], toneCv[i], biasCv[i], mixCv[i], gainCv[i]); };
    if (modeConstant)
    {
        processMode(modeIndex(mode), s, in, inst.outL, frames, controlsAt);
        return;
    }
    const Input modeCv = inputOf(inst, 1, s.mode);
    process(s, in, inst.outL, frames, [&](size_t i) { return controlsAt(i, modeIndex(modeCv[i])); });
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.overdrive.mode = clampCv(p.overdriveMode);
    inst.overdrive.drive = clampCv(p.overdriveDrive);
    inst.overdrive.tone = clampCv(p.overdriveTone);
    inst.overdrive.bias = clampCv(p.overdriveBias);
    inst.overdrive.mix = clampCv(p.overdriveMix);
    inst.overdrive.gain = clampCv(p.overdriveGain);
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
        return false;
    auto &s = inst.overdrive;
    if (strcmp(name, "mode") == 0) s.mode = clampCv(value);
    else if (strcmp(name, "drive") == 0) s.drive = clampCv(value);
    else if (strcmp(name, "tone") == 0) s.tone = clampCv(value);
    else if (strcmp(name, "bias") == 0) s.bias = clampCv(value);
    else if (strcmp(name, "mix") == 0) s.mix = clampCv(value);
    else if (strcmp(name, "gain") == 0) s.gain = clampCv(value);
    else return false;
    return true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.overdriveMode = clampCv(presetparser::getFloat(p, "mode", 0.0f));
    out.overdriveDrive = clampCv(presetparser::getFloat(p, "drive", 5.0f));
    out.overdriveTone = clampCv(presetparser::getFloat(p, "tone", 7.0f));
    out.overdriveBias = clampCv(presetparser::getFloat(p, "bias", 5.0f));
    out.overdriveMix = clampCv(presetparser::getFloat(p, "mix", 10.0f));
    out.overdriveGain = clampCv(presetparser::getFloat(p, "gain", 10.0f));
}

} // namespace nodes::overdrive
