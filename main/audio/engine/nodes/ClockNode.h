#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

#include "../CvConventions.h"
#include "../MasterClock.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Trigger/BPM/Run outputs, all driven by the single device-wide
// synth::masterClock() (MasterClock.h) - mirrors main.js's Clock widget
// (fireClockPulse/restartClockTimer), but sample-accurate instead of per-JS
// setInterval. Each instance only owns its own pulse width (pulseMs) and
// phase accumulator (ClockState in NodeState.h); tempo comes from the shared
// master clock, so every Clock node in the graph stays in sync with every
// other one.
// While the transport runs or an incoming MIDI clock leads, the steps come from its grid instead
// (Transport.h), which also is what the outgoing clock counts on.
namespace nodes::clock
{

// One step of a node's own clock: true on the sample a step begins.
inline bool stepDue(float &phaseSec, bool &skipLine, float periodSec, float dtSec, size_t sample)
{
    const synth::ClockGrid &grid = synth::transport().grid();
    if (grid.active)
    {
        if (static_cast<int32_t>(sample) != grid.lineSample)
        {
            phaseSec += dtSec;
            return false;
        }
        phaseSec = 0.0f;
        return !std::exchange(skipLine, false);
    }
    skipLine = false;
    if (!(periodSec > 0.0f)) return false;
    phaseSec += dtSec;
    if (phaseSec < periodSec) return false;
    phaseSec = fmodf(phaseSec, periodSec); // phase preserved, no drift
    return true;
}

// A sequencer started by hand has just played step one. If that was shortly before a line of the grid, the line
// belongs to step one as well, otherwise step two would follow at once.
inline bool startedBeforeLine(size_t sample)
{
    const synth::ClockGrid &grid = synth::transport().grid();
    const float phase = grid.phase + grid.phasePerSample * static_cast<float>(sample);
    return grid.active && phase - floorf(phase) > 0.5f;
}

inline void render(NodeInstance &inst, size_t frames)
{
    auto &s = inst.clock;
    const float bpm = synth::masterTempo();
    const float run = synth::transport().grid().running ? cv::kGateOnVolts : cv::kGateOffVolts;
    float *runOut = outputPortBuffer(inst, 2);
    bool never = false;
    // Four sixteenth-note triggers per BPM beat; leave a low phase between them.
    const float periodSec = bpm > 0.0f ? 15.0f / bpm : 0.0f;
    const float pulseSec = fminf(s.pulseMs * 0.001f, periodSec * 0.5f);
    const float dtSec = 1.0f / static_cast<float>(synth::kSampleRate);
    // Preserve the legacy "frequency" port ID; publish the tempo directly.
    for (size_t i = 0; i < frames; ++i)
    {
        if (periodSec > 0.0f)
        {
            stepDue(s.phaseSec, never, periodSec, dtSec, i);
            s.pulseActive = s.phaseSec < pulseSec;
        }
        else
        {
            s.pulseActive = false;
        }
        inst.outL[i] = s.pulseActive ? cv::kGateOnVolts : cv::kGateOffVolts;
        inst.outR[i] = bpm;
        if (runOut != nullptr) runOut[i] = run;
    }
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    inst.clock.pulseMs = p.clockPulseMs;
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    if (name == nullptr)
    {
        return false;
    }
    if (strcmp(name, "pulseMs") == 0)
    {
        inst.clock.pulseMs = value;
        return true;
    }
    return false;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.clockPulseMs = presetparser::getFloat(p, "pulseMs", 100.0f);
}

} // namespace nodes::clock
