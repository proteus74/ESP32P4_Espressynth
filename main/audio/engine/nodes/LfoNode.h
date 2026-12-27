#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"
#include "../Wavetable.h"

// Free-running LFO (sine/square/triangle/sawtooth/noise) with reset/one-shot/
// global modes. The Wavetable widget (nodes/WavetableNode.h) shares LfoState,
// globalUpdate() and the reset/one-shot semantics. LfoState (value member) stays in NodeState.h.
namespace nodes::lfo
{

constexpr float kMaxRateHz = 500.0f;
constexpr int kMorphPort = 8; // "morph", only audible with WaveType::Wavetable (audio-rate)

inline float clampRate(float value)
{
    if (!(value >= 0.0f)) return 0.0f;
    return value > kMaxRateHz ? kMaxRateHz : value;
}

inline float clampRate(float value, float maxRate)
{
    const float limit = clampRate(maxRate);
    const float safe = value >= 0.0f ? value : 0.0f;
    return safe > limit ? limit : safe;
}

// "rate" (port 4), "gain" (5) and - LFO only - "phase" (6): a wired source overrides the
// widget's own slider value once per block, with the same mapping the browser preview uses
// (rate: 0-10V -> 0..maxRate, gain: 0-10V, phase: degrees -180..180).
inline void applyPortOverrides(NodeInstance &inst, bool hasPhasePort)
{
    using namespace noderender;
    auto &s = inst.lfo;
    auto fed = [&](int port)
    { return controlPortConnected(inst, port) || (inst.audioConnectedPortMask & synth::portBit(port)) != 0; };
    auto volts = [&](int port)
    {
        const float v = portSample(inst, port, 0);
        return !(v >= 0.0f) ? 0.0f : (v > cv::kMaxVolts ? cv::kMaxVolts : v);
    };
    if (fed(4)) s.rate = clampRate(volts(4) * s.maxRateHz / cv::kMaxVolts, s.maxRateHz);
    if (fed(5)) s.gain = volts(5);
    if (hasPhasePort && fed(6))
    {
        const float deg = portSample(inst, 6, 0);
        s.phaseOffsetDeg = deg < -180.0f ? -180.0f : (deg > 180.0f ? 180.0f : deg);
    }
    // "delay" (port 7, LFO only): 0-10V -> 0..5 s fade-in after a reset edge.
    if (hasPhasePort && fed(7)) s.delaySec = volts(7) * 0.5f;
}

// Global mode, called by Graph::renderBlock once per block for a voiced Lfo
// widget with several voice instances (`voices` = voice 0..count-1). Voice 0
// is the master whose output every other voice mirrors (see render()). The
// shared LFO belongs to the whole chord, not to voice 0's own note:
//  - it (re)starts (phase 0, One Shot re-armed) when the first note begins,
//    i.e. when "any voice sounds" rises, and when the OR over all voices'
//    reset inputs rises (so a gate patched to reset only fires for the first
//    note, later notes find it already high);
//  - while any voice still sounds it keeps running / holding its One Shot end
//    state for everybody, no matter which voice was played first or released;
//  - once every voice is silent it stops, and the next note starts it anew.
// Returns true when the master must be rendered this block. When global is
// off it just clears the flags and returns false (each voice runs alone).
inline bool globalUpdate(NodeInstance *voices, uint16_t count, bool anySounding)
{
    using namespace noderender;
    auto &s = voices[0].lfo;
    const bool modeFed = controlPortConnected(voices[0], 2) ||
                         (voices[0].audioConnectedPortMask & static_cast<uint8_t>(1u << 2)) != 0;
    const bool globalActive = modeFed ? (portSample(voices[0], 2, 0) >= cv::kGateThresholdVolts) : s.global;
    s.globalManaged = globalActive;
    if (!globalActive)
    {
        s.globalRunning = false;
        s.globalResetPrev = false;
        return false;
    }
    bool resetOr = false;
    for (uint16_t v = 0; v < count && !resetOr; ++v)
    {
        const NodeInstance &voice = voices[v];
        const bool resetFed = controlPortConnected(voice, 0) ||
                              (voice.audioConnectedPortMask & static_cast<uint8_t>(1u << 0)) != 0;
        resetOr = resetFed && portSample(voice, 0, 0) >= cv::kGateThresholdVolts;
    }
    const bool restart = (resetOr && !s.globalResetPrev) || (anySounding && !s.globalRunning);
    s.globalResetPrev = resetOr;
    s.globalRunning = anySounding;
    if (restart)
    {
        s.phaseGen.resetPhase();
        s.linearPos = 0.0f;
        const bool oneShotFed = controlPortConnected(voices[0], 1) ||
                                (voices[0].audioConnectedPortMask & static_cast<uint8_t>(1u << 1)) != 0;
        const bool oneShotOn = oneShotFed ? (portSample(voices[0], 1, 0) >= cv::kGateThresholdVolts) : s.oneShot;
        if (oneShotOn)
        {
            s.oneShotDone = false;
            s.oneShotAccum = 0.0f;
        }
    }
    return anySounding;
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    const float kSampleRate = static_cast<float>(synth::kSampleRate);
    auto &s = inst.lfo;
    // "global" (port 2, control-only - see isControlOnlyInput): same
    // dual-source-fed check as reset/oneShot below. >=kGateThresholdVolts
    // (or the "Global" UI toggle when unconnected) makes voice 0 of this
    // widget authoritative - every other voice just mirrors voice 0's
    // already-rendered output instead of computing its own phase (see
    // Graph::renderBlock's matching force-active handling for voice 0 of a
    // global Lfo widget, needed so voice 0 keeps advancing even while its
    // own note is idle).
    const bool modeFed = controlPortConnected(inst, 2) || (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 2)) != 0;
    const bool globalActive = modeFed ? (portSample(inst, 2, 0) >= cv::kGateThresholdVolts) : s.global;
    if (globalActive && inst.primary != nullptr && inst.primary != &inst)
    {
        // A true buffer VIEW (aliasing inst.outL directly to inst.primary->
        // outL, plan section 5's literal wording) was considered and
        // rejected: Graph::renderBlock's per-instance idle-silence handling
        // (the "first silent block after activity" memset) operates on each
        // instance's OWN outL independently - if a non-primary voice went
        // idle while primary/other mirrored voices stayed active, that
        // memset would zero the SHARED buffer out from under all of them.
        // A plain bulk copy has no such hazard and is already about as
        // cheap as this gets - memcpy instead of a manual per-sample loop
        // lets the compiler/hardware use a wider copy than one float at a
        // time.
        // A sleeping voice 0 is silent, and its buffer may hold another widget's block.
        if (inst.primary->wasRenderedLastBlock)
            memcpy(inst.outL, inst.primary->outL, frames * sizeof(float));
        else
            noderender::emitSilence(inst, frames);
        return;
    }
    // The LFO's "value" output always swings within the project's 0-10V CV
    // window (matches every other CV-carrying port, see CvConventions.h).
    // gain (0-10V) is the peak-to-peak-ish swing: in "auto" zero-point
    // mode the output ranges [0, gain] (halfSwing = gain/2,
    // center = halfSwing); in "fixed" mode the same +/-halfSwing excursion
    // is centered on the user-set zeroPoint instead. Default gain=10V
    // + auto mode reproduces the old fixed-5V-center/full-swing behavior
    // exactly.
    applyPortOverrides(inst, true);
    // Degrees -> 0..1 fraction, added on every phaseGen evaluation (see
    // PhaseOsc::currentSample/process) - so a reset
    // (phaseGen.resetPhase() below) automatically lands exactly at this
    // offset, without resetPhase() itself needing to know about it.
    const float phaseOffset = s.phaseOffsetDeg / 360.0f;
    // Reset (port 0) and One Shot (port 1), both control-rate: a port counts
    // as "fed" via either a ControlRoute (Knob/Button by paramName -
    // controlConnectedPortMask) or a genuine DSP edge (wired directly from
    // another node's output - audioConnectedPortMask), same dual-source
    // check as every other control-only input (see Oscillator's
    // pitchCv/tune). When One Shot's port is unconnected, its UI toggle
    // (s.oneShot) is the fallback - matches ReverbLight's bypass pattern.
    // In global mode the reset input is consumed by globalUpdate() (OR over
    // all voices), not per instance.
    const bool resetFed = !s.globalManaged &&
                          (controlPortConnected(inst, 0) || (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 0)) != 0);
    const float resetVal = resetFed ? portSample(inst, 0, 0) : 0.0f;
    const bool resetAbove = resetVal >= cv::kGateThresholdVolts;
    const bool resetEdge = resetFed && resetAbove && !s.resetPrev;
    if (resetFed)
    {
        s.resetPrev = resetAbove;
    }
    const bool oneShotFed = controlPortConnected(inst, 1) || (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 1)) != 0;
    const bool oneShotOn = oneShotFed ? (portSample(inst, 1, 0) >= cv::kGateThresholdVolts) : s.oneShot;
    if (resetEdge)
    {
        s.phaseGen.resetPhase();
        s.linearPos = 0.0f;
        if (oneShotOn)
        {
            // Re-arm: play exactly one fresh cycle from this edge.
            s.oneShotDone = false;
            s.oneShotAccum = 0.0f;
        }
    }
    const float fullSwing = s.gain * 0.5f;
    // LFO delay (DX7 style): after a reset edge the swing fades in linearly over delaySec
    // while the center stays put. Block-stepped (one value per block), which is plenty for a
    // multi-second fade. Without a patched reset the LFO fades in once after the preset loads.
    if (resetEdge)
        s.delayElapsed = 0.0f;
    float fade = 1.0f;
    if (s.delaySec > 0.0f)
    {
        fade = s.delayElapsed >= s.delaySec ? 1.0f : s.delayElapsed / s.delaySec;
        s.delayElapsed += static_cast<float>(frames) / kSampleRate;
    }
    const float halfSwing = fullSwing * fade;
    const float clampLo = 0.0f;
    const float clampHi = cv::kMaxVolts;
    // "zeroPoint" (port 3, control-only - see isControlOnlyInput): same
    // dual-source-fed check as reset/oneShot/global above. A connected CV
    // SUBSTITUTES the "Fixed" Offset slider's own zeroPoint outright (same
    // pattern as Oscillator's tuneVolts), read once per block like every
    // other control-only input here - a center-shift has no need for
    // per-sample resolution. Not wired: falls back to the widget's own
    // Offset slider, unchanged from before.
    const bool zeroPointFed = controlPortConnected(inst, 3) || (inst.audioConnectedPortMask & static_cast<uint8_t>(1u << 3)) != 0;
    const float zeroPointVolts = zeroPointFed ? portSample(inst, 3, 0) : s.zeroPoint;
    const float center = s.zeroPointFixed ? zeroPointVolts : fullSwing;
    // LinearUp/LinearDown: free-running they repeat like a sawtooth (wrapping
    // ramp); with One Shot they run exactly one non-wrapping ramp from the
    // reset edge and then HOLD the end value (a Sawtooth would fall back to
    // its start instead). Tracked in linearPos because phaseGen wraps and
    // can't represent "finished".
    if (isLinearWave(s.wave))
    {
        const float step = s.rate / kSampleRate;
        const bool up = s.wave == WaveType::LinearUp;
        for (size_t i = 0; i < frames; ++i)
        {
            float pos = s.linearPos + phaseOffset;
            pos = oneShotOn ? clampf(pos, 0.0f, 1.0f) : pos - floorf(pos);
            const float raw = up ? 2.0f * pos - 1.0f : 1.0f - 2.0f * pos;
            inst.outL[i] = clampf(center + raw * halfSwing, clampLo, clampHi);
            if (oneShotOn && s.oneShotDone)
                continue;
            s.linearPos += step;
            if (oneShotOn)
            {
                if (s.linearPos > 1.0f)
                    s.linearPos = 1.0f;
                s.oneShotAccum += step;
                if (s.oneShotAccum >= 1.0f)
                {
                    s.oneShotDone = true;
                    s.oneShotAccum = 0.0f;
                }
            }
            else
            {
                s.linearPos -= floorf(s.linearPos);
            }
        }
        return;
    }
    // One Shot forces the per-sample path unconditionally (it must freeze
    // mid-block the instant a full cycle completes - the fast interpolated
    // Sine path below only samples phaseGen at the two block boundaries and
    // can't represent that). Any reset edge also forces per-sample even for
    // a Sine wave, so the interpolated path can't "swallow" a reset pulse
    // landing mid-block.
    // Wavetable: same table sampling as nodes/WavetableNode.h, plus this LFO's phase, offset and
    // delay. No bank yet (switched live before the browser's upload arrived): a sine, like FM.
    if (s.wave == WaveType::Wavetable)
    {
        const bool morphFed = controlPortConnected(inst, kMorphPort) || (inst.audioConnectedPortMask & synth::portBit(kMorphPort)) != 0;
        const float manualMorph = s.morph * cv::kInvMaxVolts;
        const float step = s.rate / kSampleRate;
        const uint32_t inc = PhaseOsc::toPhaseInt(step);
        const uint32_t offset = PhaseOsc::toPhaseInt(phaseOffset);
        for (size_t i = 0; i < frames; ++i)
        {
            const uint32_t phase = s.phaseGen.phaseInt() + offset;
            const float morph = morphFed ? portSample(inst, kMorphPort, i) * cv::kInvMaxVolts : manualMorph;
            const float raw = s.wavetableBank != nullptr ? ::wavetable::sample(*s.wavetableBank, phase, morph)
                                                         : dsp::sineLookupInt(phase);
            inst.outL[i] = clampf(center + raw * halfSwing, clampLo, clampHi);
            if (oneShotOn && s.oneShotDone)
                continue; // held at the cycle start - morph still acts on it
            if (oneShotOn)
            {
                s.oneShotAccum += step;
                if (s.oneShotAccum >= 1.0f)
                {
                    s.phaseGen.resetPhase();
                    s.oneShotDone = true;
                    s.oneShotAccum = 0.0f;
                    continue;
                }
            }
            s.phaseGen.advancePhaseOnly(inc, 1);
        }
        return;
    }
    if (s.wave != WaveType::Sine && s.wave != WaveType::Noise && s.wave != WaveType::PinkNoise && !oneShotOn)
    {
        const uint32_t step = PhaseOsc::toPhaseInt(s.rate / kSampleRate);
        for (size_t i = 0; i < frames; ++i)
        {
            const float raw = s.phaseGen.currentSample(s.wave, phaseOffset);
            s.phaseGen.advancePhaseOnly(step, 1);
            inst.outL[i] = clampf(center + raw * halfSwing, clampLo, clampHi);
        }
        return;
    }
    if (s.wave != WaveType::Sine || resetEdge || oneShotOn)
    {
        for (size_t i = 0; i < frames; ++i)
        {
            if (oneShotOn && s.oneShotDone)
            {
                // Frozen (from an earlier sample this block, or an earlier
                // block entirely): the phase isn't advancing anymore, so
                // the waveform value is now constant until the next reset
                // edge re-arms it. Compute it once and fill the rest of
                // the block directly instead of recomputing the identical
                // value every remaining sample (plan section 5: "One-Shot-
                // Endwert direkt halten").
                const float frozenValue =
                    clampf(center + s.phaseGen.currentSample(s.wave, phaseOffset) * halfSwing, clampLo, clampHi);
                for (; i < frames; ++i)
                {
                    inst.outL[i] = frozenValue;
                }
                return;
            }
            const float raw = s.phaseGen.process(s.wave, s.rate, kSampleRate, phaseOffset);
            if (oneShotOn)
            {
                s.oneShotAccum += s.rate / kSampleRate;
                if (s.oneShotAccum >= 1.0f)
                {
                    s.oneShotDone = true;
                    s.oneShotAccum = 0.0f;
                }
            }
            inst.outL[i] = clampf(center + raw * halfSwing, clampLo, clampHi);
        }
        return;
    }
    const float start = clampf(center + s.phaseGen.currentSample(s.wave, phaseOffset) * halfSwing, clampLo, clampHi);
    s.phaseGen.advance(s.rate, kSampleRate, frames);
    const float end = clampf(center + s.phaseGen.currentSample(s.wave, phaseOffset) * halfSwing, clampLo, clampHi);
    const float increment = (end - start) / static_cast<float>(frames);
    float value = start;
    for (size_t i = 0; i < frames; ++i)
    {
        inst.outL[i] = value;
        value += increment;
    }
}

inline float clampVolts(float volts)
{
    if (!(volts >= 0.0f)) return 0.0f;
    return volts > cv::kMaxVolts ? cv::kMaxVolts : volts;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.lfo.wave = p.waveType;
    inst.lfo.maxRateHz = clampRate(p.lfoMaxRate);
    inst.lfo.rate = clampRate(p.lfoRate, inst.lfo.maxRateHz);
    inst.lfo.gain = p.lfoGain;
    inst.lfo.phaseOffsetDeg = p.lfoPhaseDeg;
    inst.lfo.zeroPointFixed = p.lfoZeroPointFixed;
    inst.lfo.zeroPoint = p.lfoZeroPoint;
    inst.lfo.oneShot = p.lfoOneShot;
    inst.lfo.global = p.lfoGlobal;
    inst.lfo.delaySec = p.lfoDelay;
    inst.lfo.morph = p.wavetableMorph;
    inst.lfo.wavetableBank = ::wavetable::acquire(p.wavetableBank);
}

inline void destroy(NodeInstance &inst)
{
    ::wavetable::release(inst.lfo.wavetableBank);
    inst.lfo.wavetableBank = nullptr;
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
    {
        return false;
    }
    if (strcmp(name, "rate") == 0)
    {
        inst.lfo.rate = clampRate(value, inst.lfo.maxRateHz);
        return true;
    }
    if (strcmp(name, "maxRate") == 0)
    {
        inst.lfo.maxRateHz = clampRate(value);
        inst.lfo.rate = clampRate(inst.lfo.rate, inst.lfo.maxRateHz);
        return true;
    }
    if (strcmp(name, "gain") == 0)
    {
        inst.lfo.gain = clampVolts(value);
        return true;
    }
    if (strcmp(name, "phase") == 0)
    {
        inst.lfo.phaseOffsetDeg = value;
        return true;
    }
    if (strcmp(name, "zeroPoint") == 0)
    {
        inst.lfo.zeroPoint = value;
        return true;
    }
    if (strcmp(name, "morph") == 0)
    {
        inst.lfo.morph = clampVolts(value);
        return true;
    }
    if (strcmp(name, "delay") == 0)
    {
        inst.lfo.delaySec = value < 0.0f ? 0.0f : (value > 5.0f ? 5.0f : value);
        return true;
    }
    return false;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.waveType = waveTypeFromString(presetparser::getString(p, "waveType", "sine"), false, true);
    // Wavetable: same "wavetables"/"morph" keys as the Wavetable widget. A bank is only built
    // when stored or when the wavetable waveform is selected (then the default bank).
    out.wavetableMorph = presetparser::getFloat(p, "morph", 0.0f);
    out.wavetableBank = ::wavetable::parse(p ? cJSON_GetObjectItemCaseSensitive(p, "wavetables") : nullptr,
                                           out.waveType == WaveType::Wavetable);
    out.lfoMaxRate = clampRate(presetparser::getFloat(p, "maxRate", 10.0f));
    out.lfoRate = clampRate(presetparser::getFloat(p, "rate", 2.0f), out.lfoMaxRate);
    out.lfoGain = clampVolts(presetparser::getFloat(p, "gain", 10.0f));
    out.lfoPhaseDeg = presetparser::getFloat(p, "phase", 0.0f);
    out.lfoZeroPointFixed = presetparser::getBool(p, "zeroPointFixed", false);
    out.lfoZeroPoint = presetparser::getFloat(p, "zeroPoint", 5.0f);
    out.lfoOneShot = presetparser::getBool(p, "oneShot", false);
    out.lfoGlobal = presetparser::getBool(p, "global", false);
    out.lfoDelay = presetparser::getFloat(p, "delay", 0.0f);
}

} // namespace nodes::lfo
