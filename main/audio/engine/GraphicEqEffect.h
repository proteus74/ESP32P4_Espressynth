#pragma once

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "esp_log.h"

#include "CvConventions.h"
#include "DspPrimitives.h"
#include "EqBand.h"
#include "NodeState.h"
#include "NodeTypes.h"
#include "PresetParser.h"
#include "SynthConfig.h"

namespace
{
constexpr char kGraphicEqTag[] = "GraphicEq";
constexpr float kGraphicEqBandQ = 1.41f;

} // namespace

// Eight peaking bands in a row.
inline void updateGraphicEqBand(GraphicEqState &state, int band)
{
    state.bands[band].set(EqFilterKind::Peak, state.frequencyHz[band], kGraphicEqBandQ, state.gainDb[band]);
}

inline void initGraphicEq(GraphicEqState &state, const float (&frequencyHz)[GraphicEqState::kBandCount],
                          const float (&gainDb)[GraphicEqState::kBandCount], float outputGainCv)
{
    memcpy(state.frequencyHz, frequencyHz, sizeof(state.frequencyHz));
    memcpy(state.gainDb, gainDb, sizeof(state.gainDb));
    state.outputGainCv = outputGainCv;
    for (int band = 0; band < GraphicEqState::kBandCount; ++band) updateGraphicEqBand(state, band);
}

// True if the output is silent.
inline bool processGraphicEq(GraphicEqState &state, const float *inputL, const float *inputR, float *outputL,
                             float *outputR, size_t frames, bool silentInput)
{
    if (state.bypass) return dsp::processEq(nullptr, 0, inputL, inputR, outputL, outputR, frames, silentInput);
    if (dsp::processEq(state.bands, GraphicEqState::kBandCount, inputL, inputR, outputL, outputR, frames, silentInput))
        return true;
    // Final output trim - raw 0-10V CV, 10V = unity (cv::vcaGain). Bypass is a full passthrough,
    // without it.
    const float gain = cv::vcaGain(state.outputGainCv, false);
    if (gain != 1.0f)
    {
        dsp::copyScaled(outputL, gain, outputL, frames);
        dsp::copyScaled(outputR, gain, outputR, frames);
    }
    return false;
}

inline bool updateGraphicEqBandGain(GraphicEqState &state, int band, float gainDb)
{
    if (band < 0 || band >= GraphicEqState::kBandCount) return false;
    state.gainDb[band] = gainDb;
    updateGraphicEqBand(state, band);
    return true;
}

inline bool updateGraphicEqBandFrequency(GraphicEqState &state, int band, float frequencyHz)
{
    if (band < 0 || band >= GraphicEqState::kBandCount) return false;
    state.frequencyHz[band] = frequencyHz;
    updateGraphicEqBand(state, band);
    return true;
}

inline void parsePresetGraphicEq(cJSON *p, WidgetParams &out)
{
    static constexpr float kDefaultFreq[GraphicEqState::kBandCount] = {63.0f, 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 5000.0f, 14000.0f};
    float parsedFreq[GraphicEqState::kBandCount] = {};
    char key[8];
    for (int i = 0; i < GraphicEqState::kBandCount; ++i)
    {
        snprintf(key, sizeof(key), "gain%d", i + 1);
        out.geqGainDb[i] = presetparser::getFloat(p, key, 0.0f);
        snprintf(key, sizeof(key), "freq%d", i + 1);
        parsedFreq[i] = presetparser::getFloat(p, key, kDefaultFreq[i]);
    }
    bool validFrequencies = true;
    for (int i = 0; i < GraphicEqState::kBandCount; ++i)
    {
        if (!std::isfinite(parsedFreq[i]) || parsedFreq[i] != floorf(parsedFreq[i]) || parsedFreq[i] < 20.0f ||
            parsedFreq[i] > static_cast<float>(synth::kSampleRate / 2 - 1) ||
            (i > 0 && parsedFreq[i] <= parsedFreq[i - 1]))
        {
            validFrequencies = false;
            break;
        }
    }
    if (validFrequencies)
    {
        memcpy(out.geqFreqHz, parsedFreq, sizeof(out.geqFreqHz));
    }
    else
    {
        memcpy(out.geqFreqHz, kDefaultFreq, sizeof(out.geqFreqHz));
        ESP_LOGW(kGraphicEqTag, "Invalid band frequencies; using ascending defaults");
    }
    out.geqOutputGain = presetparser::getFloat(p, "gain", 10.0f);
    out.geqBypass = presetparser::getBool(p, "bypass", false);
    for (int i = 0; i < GraphicEqState::kBandCount; ++i)
    {
        char name[16];
        snprintf(name, sizeof(name), "band%dMin", i + 1);
        out.geqBandMin[i] = presetparser::getFloat(p, name, -15.0f);
        snprintf(name, sizeof(name), "band%dMax", i + 1);
        out.geqBandMax[i] = presetparser::getFloat(p, name, 15.0f);
        snprintf(name, sizeof(name), "band%dCurve", i + 1);
        out.geqBandLog[i] = strcmp(presetparser::getString(p, name, "linear"), "log") == 0;
    }
}
