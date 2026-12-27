#pragma once

#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"

// audio-output-link / audio-input-link: eight independent mono page-boundary
// buses. GraphBuilder wires matching bus indices directly. Audio Outputs
// additionally has a 0-10V level CV for every bus.
namespace nodes::link
{

inline int gainIndex(const char *name)
{
    if (name == nullptr || strncmp(name, "gain", 4) != 0)
    {
        return -1;
    }
    const char *number = name + 4;
    if (number[0] < '1' || number[0] > '8' || number[1] != '\0')
    {
        return -1;
    }
    return number[0] - '1';
}

inline void render(NodeInstance &inst, size_t frames)
{
    for (int bus = 0; bus < static_cast<int>(synth::kLinkBusCount); ++bus)
    {
        if ((inst.passThroughPortMask & synth::portBit(bus)) != 0)
        {
            inst.silentOutputMask |= inst.silentPortMask & synth::portBit(bus);
            continue;
        }
        float *output = outputPortBuffer(inst, static_cast<uint8_t>(bus));
        const float *source = inst.inPorts[bus];
        float sourceScalar = inst.controlValue[bus];
        // A wired bus that only carries silence this block (idle voices) is
        // handled like an unwired one: no per-sample copy or gain multiply.
        float constantValue = 0.0f;
        if (source != nullptr && noderender::audioPortConstantForBlock(inst, bus, frames, constantValue) &&
            constantValue == 0.0f)
        {
            source = nullptr;
            sourceScalar = 0.0f;
        }

        // Silent bus (unwired, or wired but carrying only zeros) - 0 * gain
        // is 0 for either link type. The output buffer is only rewritten when
        // the bus was not already silent last block; nothing else writes it.
        const uint8_t busBit = static_cast<uint8_t>(1u << bus);
        if (source == nullptr && sourceScalar == 0.0f)
        {
            inst.silentOutputMask |= busBit;
            // Buses 0 and 1 are outL/outR: other widgets may have used their memory since the
            // last block (GraphBuilder's shareOutputBuffers).
            if (bus < 2 || (inst.link->zeroBusMask & busBit) == 0)
            {
                memset(output, 0, frames * sizeof(float));
                inst.link->zeroBusMask |= busBit;
            }
            continue;
        }
        inst.link->zeroBusMask &= static_cast<uint8_t>(~busBit);

        if (inst.type != NodeType::AudioInputLink)
        {
            // AudioOutputLink: plain passthrough, no gain stage - unchanged.
            if (source != nullptr)
            {
                memcpy(output, source, frames * sizeof(float));
            }
            else
            {
                for (size_t i = 0; i < frames; ++i)
                {
                    output[i] = sourceScalar;
                }
            }
            continue;
        }

        // Copy and gain-multiply merged into one pass instead of a
        // memcpy/fill followed by a separate per-sample multiply loop
        // (plan section 5, AudioOutputLink/AudioInputLink row: "Kopieren
        // und Multiplikation zusammenfassen").
        const int gainPort = static_cast<int>(synth::kLinkBusCount) + bus;
        const bool gainConnected = (inst.audioConnectedPortMask & synth::portBit(gainPort)) != 0;
        if (gainConnected)
        {
            if (source == nullptr)
            {
                for (size_t i = 0; i < frames; ++i) output[i] = sourceScalar;
            }
            dsp::multiplyByGain(source != nullptr ? source : output, inst.inPorts[gainPort], cv::kInvMaxVolts, 1.0f, output,
                                frames);
        }
        else
        {
            const float gain = cv::vcaGain(inst.link->gainCv[bus], false);
            if (source != nullptr)
            {
                dsp::copyScaled(source, gain, output, frames);
            }
            else
            {
                const float value = sourceScalar * gain;
                for (size_t i = 0; i < frames; ++i)
                {
                    output[i] = value;
                }
            }
        }
    }
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    if (inst.type != NodeType::AudioInputLink || inst.link == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < synth::kLinkBusCount; ++i)
    {
        const float gain = p.linkGain[i];
        inst.link->gainCv[i] = gain < 0.0f ? 0.0f : (gain > cv::kMaxVolts ? cv::kMaxVolts : gain);
    }
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    const int index = gainIndex(name);
    if (inst.type != NodeType::AudioInputLink || inst.link == nullptr || index < 0)
    {
        return false;
    }
    inst.link->gainCv[index] = value < 0.0f ? 0.0f : (value > cv::kMaxVolts ? cv::kMaxVolts : value);
    return true;
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    cJSON *gains = p != nullptr ? cJSON_GetObjectItemCaseSensitive(p, "gains") : nullptr;
    if (!cJSON_IsArray(gains))
    {
        return;
    }
    int i = 0;
    cJSON *gain = nullptr;
    cJSON_ArrayForEach(gain, gains)
    {
        if (i >= static_cast<int>(synth::kLinkBusCount))
        {
            break;
        }
        if (cJSON_IsNumber(gain))
        {
            const float value = static_cast<float>(gain->valuedouble);
            out.linkGain[i] = value < 0.0f ? 0.0f : (value > cv::kMaxVolts ? cv::kMaxVolts : value);
        }
        ++i;
    }
}

} // namespace nodes::link
