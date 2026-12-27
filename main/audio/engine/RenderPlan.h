#pragma once

#include <cstdint>

#include "NodeTypes.h"
#include "SynthConfig.h"

// What Graph::renderBlock() has to know per widget, voice and cable, resolved once at the end of
// GraphBuilder::build(). Looking this up in widgets[], instances[] and edges[] for every block cost
// about 200 us of the 2900 us with twelve voices, for things that never change after the build.
// Widgets that are not needed (WidgetSlot::needed) and everything around them are not part of it.
struct RenderPlan
{
    // Voices as bits. Voice groups are the rows of Graph::awakeVoices, plus one row for
    // everything that always renders.
    using VoiceMask = uint32_t;
    static_assert(SYNTH_VOICE_COUNT <= 32, "VoiceMask holds 32 voices");
    static constexpr uint8_t kMaxVoiceGroups = 8;
    static constexpr uint8_t kAlwaysAwake = kMaxVoiceGroups;

    // One widget, in render order.
    struct Step
    {
        uint16_t widget = 0;
        uint16_t instanceBase = 0;
        uint8_t instanceCount = 0;
        uint8_t group = kAlwaysAwake;      // decides which voices render and pass their output on
        uint8_t soundGroup = kAlwaysAwake; // "this voice sounds", also for a widget that renders when idle
        NodeType type = NodeType::Unknown;
        VoiceMask voices = 0;   // one bit per instance
        VoiceMask feedback = 0; // instances with a feedback cable on an input
        VoiceMask rendered = 0; // rendered in the last block (render task only)
    };

    // A per-voice widget whose state tells whether its voice still sounds.
    struct Envelope
    {
        uint16_t instanceBase = 0;
        uint8_t group = 0;
        NodeType type = NodeType::Unknown;
        VoiceMask voices = 0;
        VoiceMask alwaysSounding = 0; // a wired gate is only noticed by rendering
    };

    // Input buffers to prepare before anything renders.
    struct Inputs
    {
        uint16_t instance = 0;
        uint8_t group = kAlwaysAwake;
        uint8_t voice = 0;
        synth::PortMask clear = 0;    // cables add up here
        synth::PortMask control = 0;  // holds NodeInstance::controlValue
        synth::PortMask defaults = 0; // no cable: ports::audioInDefault()
    };

    // A cable whose signal is added to an input buffer.
    struct Sum
    {
        const float *from = nullptr;
        float *to = nullptr;
        float scale = 1.0f;
        uint8_t group = kAlwaysAwake; // of the target
        uint8_t voice = 0;
        uint8_t monitoredVoice = 0xFF; // only while Graph::monitorVoiceIndex is this voice
        uint8_t fromPort = 0;
        uint8_t toPort = 0;
        uint16_t toInstance = 0;
    };

    // A cable whose target reads the source's buffer: only what is known about the block travels.
    struct View
    {
        uint16_t toInstance = 0;
        uint8_t fromPort = 0;
        uint8_t toPort = 0;
        uint8_t group = kAlwaysAwake;
        uint8_t voice = 0;
    };

    // First cable of an instance; the next entry holds the end.
    struct Cables
    {
        uint16_t sum = 0;
        uint16_t view = 0;
    };

    Step *steps = nullptr;
    Envelope *envelopes = nullptr;
    Inputs *inputs = nullptr;
    Sum *sums = nullptr;
    View *views = nullptr;
    Cables *cables = nullptr;
    void *storage = nullptr;
    uint16_t stepCount = 0;
    uint16_t envelopeCount = 0;
    uint16_t inputCount = 0;
    bool readsMicrophone = false; // SynthEngine fetches the inputs only for a widget that plays them
    bool readsLineIn = false;
    VoiceMask withoutEnvelope = 0; // bit = voice group: nothing says when its voices fall silent
};
