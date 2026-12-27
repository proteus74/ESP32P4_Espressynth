#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "esp_heap_caps.h"

#include "../ControlStride.h"
#include "../CvConventions.h"
#include "../DspPrimitives.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// A compact digital model of the CEM3320's four independently usable filter
// sections. The stages are TPT one-poles with a feedback path and a small,
// deliberately asymmetric soft clip in that path. This keeps the four-pole
// Prophet-style low-pass response while allowing the two-pole low-pass,
// band-pass and high-pass taps exposed by the CEM3320's configurable wiring.
namespace nodes::curtisfilter
{

using noderender::clampf;

// Six cascadable one-pole sections, 6 dB each - the slope selects how many of
// them are in circuit (the real CEM3320 wires four; this model extends the same
// idea to the 36 dB setting the UI offers).
constexpr int kCurtisMaxPoles = 6;

struct CurtisFilterState
{
    FilterKind kind = FilterKind::LowPass;
    FilterKind renderedKind = FilterKind::None;
    uint8_t slopeDb = 24;
    float cutoffCv = 5.0f;
    float cutoffMinHz = 20.0f;
    float cutoffMaxHz = 20000.0f;
    bool cutoffLog = true;
    float resonanceCv = 5.0f;
    float resonanceMinQ = 0.1f;
    float resonanceMaxQ = 20.0f;
    bool resonanceLog = true;
    bool global = false;
    float cutoffLog2Ratio = 0.0f;
    float resonanceLog2Ratio = 0.0f;
    float stage[kCurtisMaxPoles] = {};
    float g = 0.1f;
    float feedback = 0.0f;
    bool coeffsDirty = true;
    // Last cutoff/resonance CV actually used to compute g/feedback under a
    // genuine audio-rate edge (see render() below) - lets a stride tick skip
    // updateCoefficients() entirely when the CV hasn't actually changed
    // since the last update, instead of unconditionally recomputing on every
    // stride-th sample (plan section 3/5, same as FilterNode.h's biquad
    // path: "Unveränderte CV-Werte trotz Audio-Kabel erkennen"). Distinct
    // from cutoffCv/resonanceCv above, which are the manual/unwired scalars.
    float lastAudioCutoffCv = 0.0f;
    float lastAudioResonanceCv = 0.0f;
    bool audioCoeffsInitialized = false;

    void refreshLog2Ratios()
    {
        const float cutoffLo = cutoffMinHz <= 0.0f ? 0.0001f : cutoffMinHz;
        cutoffLog2Ratio = log2f(cutoffMaxHz / cutoffLo);
        const float resonanceLo = resonanceMinQ <= 0.0f ? 0.0001f : resonanceMinQ;
        resonanceLog2Ratio = log2f(resonanceMaxQ / resonanceLo);
    }
};

namespace
{
inline float cutoffHz(const CurtisFilterState &s, float cutoffCv)
{
    const float sampleRate = static_cast<float>(synth::kSampleRate);
    float hz = s.cutoffLog ? cv::cvToRangeLogFast(cutoffCv, s.cutoffMinHz, s.cutoffLog2Ratio)
                           : cv::cvToRange(cutoffCv, s.cutoffMinHz, s.cutoffMaxHz, false);
    if (hz < 20.0f)
        hz = 20.0f;
    if (hz > sampleRate * 0.5f - 100.0f)
        hz = sampleRate * 0.5f - 100.0f;
    return hz;
}

inline float resonanceQ(const CurtisFilterState &s, float resonanceCv)
{
    const float q = s.resonanceLog ? cv::cvToRangeLogFast(resonanceCv, s.resonanceMinQ, s.resonanceLog2Ratio)
                                   : cv::cvToRange(resonanceCv, s.resonanceMinQ, s.resonanceMaxQ, false);
    return q < 0.05f ? 0.05f : q;
}

inline float tptG(float hz)
{
    // TPT one-pole uses tan(pi*f/Fs), i.e. half the cycle-normalized
    // frequency. Using f/Fs directly makes tan() change sign above Fs/4;
    // the defensive clamp then turns the filter into an almost-DC integrator
    // and high frequencies disappear around 11-17 kHz.
    const float phase = 0.5f * hz / static_cast<float>(synth::kSampleRate);
    const float sinW = dsp::sineLookup(phase);
    const float cosW = dsp::sineLookup(phase + 0.25f);
    const float tanW = sinW / (std::fabs(cosW) < 0.0001f ? 0.0001f : cosW);
    return tanW / (1.0f + tanW);
}

// The soft clip, drive included, as straight pieces "offset + slope * volts": positive and negative
// halves clip differently (drive 1.08 and 0.96). Three clips per sample and voice are most of what
// this filter costs, and each step of one waits several cycles for the FPU: this form needs the
// fewest steps in a row.
struct ClipTable
{
    static constexpr int kSegments = 512; // power of two: one compare checks two indices at once
    static constexpr float kRangeVolts = 20.0f;
    static constexpr float kIndexScale = kSegments / (2.0f * kRangeVolts);
    static constexpr float kIndexOffset = kSegments / 2;
    struct Segment
    {
        float offset, slope;
    };
    Segment segments[kSegments];
    float low, high; // beyond the range

    static float curve(float volts)
    {
        return cv::kAudioPeakVolts * tanhf(volts * cv::kInvAudioPeakVolts * (volts < 0.0f ? 0.96f : 1.08f));
    }
    // Moving the corners a little to the outside of the curve halves the error of the straight
    // pieces. Zero stays exact: silence in, silence out.
    static float corner(int i)
    {
        const float step = 1.0f / kIndexScale;
        const float volts = (static_cast<float>(i) - kIndexOffset) * step;
        if (i == kSegments / 2) return 0.0f;
        return curve(volts) - (curve(volts + step) - 2.0f * curve(volts) + curve(volts - step)) / 16.0f;
    }
    ClipTable()
    {
        for (int i = 0; i < kSegments; ++i)
        {
            const float left = corner(i);
            const float slope = (corner(i + 1) - left) * kIndexScale;
            segments[i] = {left - slope * (static_cast<float>(i) - kIndexOffset) / kIndexScale, slope};
        }
        low = corner(0);
        high = corner(kSegments);
    }
};
inline const ClipTable clipTable;

inline int32_t clipIndex(float volts)
{
    return static_cast<int32_t>(volts * ClipTable::kIndexScale + ClipTable::kIndexOffset);
}

inline float clipPiece(float volts, int32_t index)
{
    const ClipTable::Segment &segment = clipTable.segments[index];
    return segment.offset + segment.slope * volts;
}

// NaN (and everything too large for the conversion) has an index outside the table as well.
inline bool clipInRange(int32_t index)
{
    return static_cast<uint32_t>(index) < static_cast<uint32_t>(ClipTable::kSegments);
}

inline float asymmetricClip(float volts)
{
    const int32_t index = clipIndex(volts);
    if (clipInRange(index)) [[likely]] return clipPiece(volts, index);
    if (volts != volts) return volts; // NaN must reach the graph's non-finite recovery
    return volts < 0.0f ? clipTable.low : clipTable.high;
}

using cv::filterKindFromCv;
using cv::slopeDbFromCv;

inline int poleCount(uint8_t slopeDb)
{
    const int poles = slopeDb / 6;
    return poles < 1 ? 1 : (poles > kCurtisMaxPoles ? kCurtisMaxPoles : poles);
}

inline float feedbackFromQ(const CurtisFilterState &s, float q, int poles)
{
    const float qSpan = s.resonanceMaxQ - s.resonanceMinQ;
    const float normalized = qSpan > 0.0001f
                                 ? (q - s.resonanceMinQ) / qSpan
                                 : 0.0f;
    const float amount = clampf(normalized, 0.0f, 1.0f);
    // Shallower ladders reach oscillation with less loop gain than the deep
    // ones. Keep every range musical and bounded below unity.
    const float ceiling = poles >= 4 ? 0.985f : 0.94f;
    return amount * ceiling;
}

inline float ladderG(const CurtisFilterState &s, float cutoffCv)
{
    return clampf(tptG(cutoffHz(s, cutoffCv)), 0.0001f, 0.9995f);
}

inline void updateCoefficients(CurtisFilterState &s, float cutoffCv, float resonanceCv, int poles)
{
    s.g = ladderG(s, cutoffCv);
    s.feedback = isShelfKind(s.kind) ? 0.0f : feedbackFromQ(s, resonanceQ(s, resonanceCv), poles);
    s.coeffsDirty = false;
}

// The requested response as a mix of the filter input and the last two one-pole outputs, which
// behave like a two-pole section - the same identity the CEM3320's configurable wiring exploits
// (LP = last, BP = previous - last, HP = input - 2 * previous + last, LP + 2*BP + HP = in).
struct OutputMix
{
    float input, previous, last;
};

inline OutputMix outputMixForKind(FilterKind kind, float shelfMix)
{
    switch (kind)
    {
    case FilterKind::None:
        return {1.0f, 0.0f, 0.0f};
    case FilterKind::LowPass:
        return {0.0f, 0.0f, 1.0f};
    case FilterKind::BandPass:
        return {0.0f, 1.0f, -1.0f};
    case FilterKind::HighPass:
        return {1.0f, -2.0f, 1.0f};
    case FilterKind::Notch:
        return {1.0f, -2.0f, 2.0f};
    case FilterKind::AllPass:
        return {1.0f, -4.0f, 4.0f};
    case FilterKind::LowShelf:
        return {1.0f, 0.0f, shelfMix};
    case FilterKind::HighShelf:
        return {1.0f + shelfMix, -2.0f * shelfMix, shelfMix};
    }
    return {0.0f, 0.0f, 1.0f};
}

// Poles as a template parameter: the ladder unrolls and its state stays in registers for the
// whole block instead of being loaded and stored for every pole of every sample.
template <int Poles>
inline void renderLadder(NodeInstance &inst, const float *cutoffCv, const float *resonanceCv, const OutputMix mix,
                         size_t frames)
{
    CurtisFilterState &s = *inst.curtisFilter;
    const float heldInput = inst.controlValue[0];
    const float *in = inst.inPorts[0] != nullptr ? inst.inPorts[0] : &heldInput;
    const size_t inStep = inst.inPorts[0] != nullptr ? 1 : 0;
    float *out = inst.outL;
    float s0 = s.stage[0], s1 = s.stage[1], s2 = s.stage[2], s3 = s.stage[3], s4 = s.stage[4], s5 = s.stage[5];
    float &tail = Poles == 1 ? s0 : Poles == 2 ? s1 : Poles == 3 ? s2 : Poles == 4 ? s3 : Poles == 5 ? s4 : s5;

    // The output of a sample is clipped together with the feedback of the next one: neither needs
    // the other, so each uses the cycles the other one waits for the FPU.
    float unclipped = 0.0f;
    float beforeFirst;
    float *slot = &beforeFirst;

    const size_t step = cutoffCv != nullptr || resonanceCv != nullptr ? synth::controlStride() : frames;
    for (size_t begin = 0; begin < frames; begin += step)
    {
        if (cutoffCv != nullptr || resonanceCv != nullptr)
        {
            const float cutoff = cutoffCv != nullptr ? cutoffCv[begin] : s.cutoffCv;
            const float resonance = resonanceCv != nullptr ? resonanceCv[begin] : s.resonanceCv;
            if (!s.audioCoeffsInitialized || s.coeffsDirty || cutoff != s.lastAudioCutoffCv || resonance != s.lastAudioResonanceCv)
            {
                // An envelope on the cutoff leaves the resonance alone: skip its half then.
                if (s.audioCoeffsInitialized && !s.coeffsDirty && resonance == s.lastAudioResonanceCv)
                    s.g = ladderG(s, cutoff);
                else
                    updateCoefficients(s, cutoff, resonance, Poles);
                s.lastAudioCutoffCv = cutoff;
                s.lastAudioResonanceCv = resonance;
                s.audioCoeffsInitialized = true;
            }
        }
        const float g = s.g;
        const float h = 1.0f - g;
        const float feedback = s.feedback;
        float throughGain = g;
        for (int p = 1; p < Poles; ++p) throughGain *= g;
        const size_t end = frames - begin < step ? frames : begin + step;
        for (size_t i = begin; i < end; ++i)
        {
            const float driven = tail * feedback;
            const int32_t drivenIndex = clipIndex(driven);
            const int32_t outputIndex = clipIndex(unclipped);
            // What the poles already hold reaches the end of the ladder whatever the new input is.
            float held = s0;
            if constexpr (Poles > 1) held = held * g + s1;
            if constexpr (Poles > 2) held = held * g + s2;
            if constexpr (Poles > 3) held = held * g + s3;
            if constexpr (Poles > 4) held = held * g + s4;
            if constexpr (Poles > 5) held = held * g + s5;
            float bent;
            if (clipInRange(drivenIndex | outputIndex)) [[likely]]
            {
                bent = clipPiece(driven, drivenIndex);
                *slot = clipPiece(unclipped, outputIndex);
            }
            else
            {
                bent = asymmetricClip(driven);
                *slot = asymmetricClip(unclipped);
            }
            slot = &out[i];

            const float input = *in;
            in += inStep;
            float previous = asymmetricClip(input + bent);
            const float last = previous * throughGain + held * h;
            // The poles one after the other: y = g * x + (1 - g) * state, state' = 2 * y - state.
            const auto pole = [&](float &state) {
                previous = previous * g + state * h;
                state = 2.0f * previous - state;
            };
            if constexpr (Poles > 1) pole(s0);
            if constexpr (Poles > 2) pole(s1);
            if constexpr (Poles > 3) pole(s2);
            if constexpr (Poles > 4) pole(s3);
            if constexpr (Poles > 5) pole(s4);
            tail = 2.0f * last - tail;
            unclipped = input * mix.input + previous * mix.previous + last * mix.last;
        }
    }
    *slot = asymmetricClip(unclipped);
    const float stages[kCurtisMaxPoles] = {s0, s1, s2, s3, s4, s5};
    for (int p = 0; p < Poles; ++p) s.stage[p] = stages[p];
}
} // namespace

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    CurtisFilterState &s = *inst.curtisFilter;
    const bool typeFed = controlPortConnected(inst, 1) ||
                         (inst.audioConnectedPortMask & synth::portBit(1)) != 0;
    const FilterKind kind = typeFed ? filterKindFromCv(portSample(inst, 1, 0)) : s.kind;
    if (kind == FilterKind::None)
    {
        s.renderedKind = FilterKind::None;
        for (size_t i = 0; i < frames; ++i)
        {
            inst.outL[i] = portSample(inst, 0, i);
        }
        return;
    }
    // "slope" (Port-Index 2) - discrete 0-10V selector, six steps of 6 dB, one
    // ladder section per pole.
    const bool slopeFed = controlPortConnected(inst, 2) ||
                          (inst.audioConnectedPortMask & synth::portBit(2)) != 0;
    if (slopeFed)
    {
        const uint8_t fedSlope = slopeDbFromCv(portSample(inst, 2, 0));
        if (fedSlope != s.slopeDb)
        {
            s.slopeDb = fedSlope;
            s.coeffsDirty = true;
            s.audioCoeffsInitialized = false;
        }
    }
    if (kind != s.renderedKind)
    {
        s.renderedKind = kind;
        s.coeffsDirty = true;
        s.audioCoeffsInitialized = false;
    }
    const bool globalPortFed = controlPortConnected(inst, 5) ||
                               (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 5)) != 0;
    const bool globalActive = globalPortFed ? (portSample(inst, 5, 0) >= cv::kGateThresholdVolts) : s.global;
    const NodeInstance &source = (globalActive && inst.primary != nullptr) ? *inst.primary : inst;
    const bool cutoffAudioFed = (source.audioConnectedPortMask & static_cast<uint8_t>(1u << 3)) != 0;
    const bool resonanceAudioFed = (source.audioConnectedPortMask & static_cast<uint8_t>(1u << 4)) != 0;
    const int poles = poleCount(s.slopeDb);

    if (!cutoffAudioFed && !resonanceAudioFed && s.coeffsDirty)
    {
        updateCoefficients(s, s.cutoffCv, s.resonanceCv, poles);
    }

    // Linear shelf gain minus one. It only depends on the scalar resonanceCv, so one powf()
    // per block instead of one per sample.
    const float shelfMix = isShelfKind(kind) ? powf(10.0f, shelfGainDbFromCv(s.resonanceCv) / 20.0f) - 1.0f : 0.0f;

    const OutputMix mix = outputMixForKind(kind, shelfMix);
    const float *cutoffCv = cutoffAudioFed ? source.inPorts[3] : nullptr;
    const float *resonanceCv = resonanceAudioFed ? source.inPorts[4] : nullptr;
    switch (poles)
    {
    case 1: renderLadder<1>(inst, cutoffCv, resonanceCv, mix, frames); break;
    case 2: renderLadder<2>(inst, cutoffCv, resonanceCv, mix, frames); break;
    case 3: renderLadder<3>(inst, cutoffCv, resonanceCv, mix, frames); break;
    case 4: renderLadder<4>(inst, cutoffCv, resonanceCv, mix, frames); break;
    case 5: renderLadder<5>(inst, cutoffCv, resonanceCv, mix, frames); break;
    default: renderLadder<6>(inst, cutoffCv, resonanceCv, mix, frames); break;
    }
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    CurtisFilterState &s = *inst.curtisFilter;
    s.kind = p.filterType;
    s.slopeDb = p.filterSlopeDb;
    s.cutoffCv = p.cutoffCv;
    s.cutoffMinHz = p.cutoffMinHz;
    s.cutoffMaxHz = p.cutoffMaxHz;
    s.cutoffLog = p.cutoffLog;
    s.resonanceCv = p.resonanceCv;
    s.resonanceMinQ = p.resonanceMinQ;
    s.resonanceMaxQ = p.resonanceMaxQ;
    s.resonanceLog = p.resonanceLog;
    s.global = p.filterGlobal;
    s.refreshLog2Ratios();
    s.coeffsDirty = true;
}

inline void destroy(NodeInstance &inst)
{
    if (inst.curtisFilter != nullptr)
    {
        heap_caps_free(inst.curtisFilter);
        inst.curtisFilter = nullptr;
    }
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    CurtisFilterState &s = *inst.curtisFilter;
    if (name == nullptr)
        return false;
    if (strcmp(name, "cutoff") == 0)
        s.cutoffCv = value;
    else if (strcmp(name, "cutoffMinHz") == 0)
        s.cutoffMinHz = value;
    else if (strcmp(name, "cutoffMaxHz") == 0)
        s.cutoffMaxHz = value;
    else if (strcmp(name, "resonance") == 0)
        s.resonanceCv = value;
    else if (strcmp(name, "resonanceMinQ") == 0)
        s.resonanceMinQ = value;
    else if (strcmp(name, "resonanceMaxQ") == 0)
        s.resonanceMaxQ = value;
    else if (strcmp(name, "slope") == 0)
        s.slopeDb = static_cast<uint8_t>(poleCount(static_cast<uint8_t>(clampf(value, 6.0f, 36.0f))) * 6);
    else if (strcmp(name, "global") == 0)
        s.global = value >= 0.5f;
    else
        return false;
    s.refreshLog2Ratios();
    s.coeffsDirty = true;
    return true;
}

inline void setKind(NodeInstance &inst, FilterKind kind)
{
    inst.curtisFilter->kind = kind;
    inst.curtisFilter->coeffsDirty = true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    // Presets older than the shared type list stored type and slope in one
    // string ("lp24", "bp12", ...) - curtisLegacy* unpacks those.
    const char *typeName = presetparser::getString(p, "filterType", "lowpass");
    out.filterType = presetparser::getBool(p, "bypass", false)
                         ? FilterKind::None
                         : curtisLegacyFilterKind(typeName);
    out.filterSlopeDb = curtisLegacySlopeDb(typeName, presetparser::getInt(p, "slope", 24));
    out.cutoffCv = presetparser::getFloat(p, "cutoff", 5.0f);
    out.cutoffMinHz = presetparser::getFloat(p, "cutoffMinHz", 20.0f);
    out.cutoffMaxHz = presetparser::getFloat(p, "cutoffMaxHz", 20000.0f);
    out.cutoffLog = strcmp(presetparser::getString(p, "cutoffCurve", "log"), "log") == 0;
    out.resonanceCv = presetparser::getFloat(p, "resonance", 5.0f);
    out.resonanceMinQ = presetparser::getFloat(p, "resonanceMinQ", 0.1f);
    out.resonanceMaxQ = presetparser::getFloat(p, "resonanceMaxQ", 20.0f);
    out.resonanceLog = strcmp(presetparser::getString(p, "resonanceCurve", "log"), "log") == 0;
    out.filterGlobal = presetparser::getBool(p, "global", false);
}

} // namespace nodes::curtisfilter

using nodes::curtisfilter::CurtisFilterState;
