#pragma once

#include <cstddef>
#include <cstring>

#include "EqBand.h"
#include "NodeState.h"
#include "NodeTypes.h"
#include "PresetParser.h"

// One-band stereo equalizer.
inline bool updateEspEq(EspEqState &state, EqFilterKind filterType, float frequencyHz, float q, float gainDb)
{
    state.filterType = filterType;
    state.frequencyHz = frequencyHz;
    state.q = q;
    state.gainDb = gainDb;
    state.band.set(filterType, frequencyHz, q, gainDb);
    return true;
}

// True if the output is silent.
inline bool processEspEq(EspEqState &state, const float *inputL, const float *inputR, float *outputL, float *outputR,
                         size_t frames, bool silentInput)
{
    if (state.bypass) return dsp::processEq(nullptr, 0, inputL, inputR, outputL, outputR, frames, silentInput);
    return dsp::processEq(&state.band, 1, inputL, inputR, outputL, outputR, frames, silentInput);
}

inline void parsePresetEspEq(cJSON *p, WidgetParams &out)
{
    out.eqFilterType = eqFilterKindFromString(presetparser::getString(p, "filterType", "peak"));
    out.eqFrequency = presetparser::getFloat(p, "frequency", 1000.0f);
    out.eqQ = presetparser::getFloat(p, "q", 1.0f);
    out.eqGainDb = presetparser::getFloat(p, "gainDb", 0.0f);
    out.eqBypass = presetparser::getBool(p, "bypass", false);
}
