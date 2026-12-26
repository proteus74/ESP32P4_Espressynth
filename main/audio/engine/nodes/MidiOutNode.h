#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../CvConventions.h"
#include "../MasterClock.h"
#include "../NodeInstance.h"
#include "../PresetParser.h"
#include "../SynthConfig.h"

// Sends notes and two controllers to connected MIDI devices. On a voice page every voice has an instance and
// sends its own note, so chords work. Ports: 0 gate, 1 pitch, 2 velocity, 3/4 the controllers.
namespace nodes::midiout
{
constexpr int kGatePort = 0, kPitchPort = 1, kVelocityPort = 2, kFirstCcPort = 3;
constexpr uint16_t kCcGapFrames = synth::kSampleRate / 100; // at most 100 values a second per controller

inline void send(uint8_t ports, uint8_t status, uint8_t data1, uint8_t data2, size_t sample)
{
    if (synth::gMidiSend != nullptr) synth::gMidiSend(ports, status, data1, data2, synth::sampleTimeUs(sample));
}

inline void noteOff(MidiOutState &s, size_t sample)
{
    if (s.heldNote < 0) return;
    send(s.heldPorts, static_cast<uint8_t>(0x80 | s.heldChannel), static_cast<uint8_t>(s.heldNote), 0, sample);
    s.heldNote = -1;
}

inline uint8_t toSevenBit(float volts)
{
    const float value = volts * (127.0f / cv::kMaxVolts) + 0.5f;
    return static_cast<uint8_t>(!(value > 0.0f) ? 0.0f : value > 127.0f ? 127.0f : value);
}

// The pitch counts at this moment only: vibrato and glide do not start new notes.
inline void noteOn(NodeInstance &inst, size_t sample)
{
    using namespace noderender;
    auto &s = inst.midiOut;
    noteOff(s, sample);
    float volts = cv::kMaxVolts * 0.5f; // C4
    if (portIsFed(inst, kPitchPort))
        volts = inst.midiPitchRampPort == kPitchPort && inst.midiPitchSamplesRemaining > 0
                    ? inst.midiPitchTargetCv // where a glide is heading
                    : portSample(inst, kPitchPort, sample);
    const long note = lroundf((volts - cv::kMaxVolts * 0.5f) * 12.0f) + 60;
    const uint8_t velocity = portIsFed(inst, kVelocityPort) ? toSevenBit(portSample(inst, kVelocityPort, sample)) : 100;
    static uint32_t counter = 0;
    s.noteStamp = ++counter;
    if (note < 0 || note > 127) return;
    s.heldNote = static_cast<int16_t>(note);
    s.heldChannel = s.channel;
    s.heldPorts = s.ports;
    send(s.ports, static_cast<uint8_t>(0x90 | s.channel), static_cast<uint8_t>(note), velocity > 0 ? velocity : 1, sample);
}

// The controllers of a voice page follow the voice that was played last, for as long as it sounds.
inline void chooseControllerVoice(NodeInstance *voices, uint16_t count, bool voiced, const bool *sounding)
{
    uint16_t last = 0;
    for (uint16_t v = 1; v < count; ++v)
        if (voices[v].midiOut.noteStamp > voices[last].midiOut.noteStamp) last = v;
    for (uint16_t v = 0; v < count; ++v)
        voices[v].midiOut.sendsControllers = v == last && (!voiced || sounding[v]);
}

inline void render(NodeInstance &inst, size_t frames)
{
    using namespace noderender;
    if (frames == 0) return;
    auto &s = inst.midiOut;

    if (s.retrigger)
    {
        // A note from MIDI-In. The voice may have been sounding already, and the key may be up again.
        s.retrigger = false;
        noteOn(inst, 0);
        s.gatePrev = true;
    }
    float constantGate = 0.0f;
    if (audioPortConstantForBlock(inst, kGatePort, frames, constantGate) &&
        (constantGate >= cv::kGateThresholdVolts) == s.gatePrev)
    {
        // Nothing to do.
    }
    else
    {
        for (size_t i = 0; i < frames; ++i)
        {
            const bool gate = portSample(inst, kGatePort, i) >= cv::kGateThresholdVolts;
            if (gate == s.gatePrev) continue;
            s.gatePrev = gate;
            gate ? noteOn(inst, i) : noteOff(s, i);
        }
    }

    for (int c = 0; c < 2; ++c)
    {
        if (s.ccWait[c] > 0)
        {
            s.ccWait[c] = s.ccWait[c] > frames ? static_cast<uint16_t>(s.ccWait[c] - frames) : 0;
            continue;
        }
        if (!s.sendsControllers || s.cc[c] < 0 || !portIsFed(inst, kFirstCcPort + c)) continue;
        const uint8_t value = toSevenBit(portSample(inst, kFirstCcPort + c, frames - 1));
        if (value == s.ccSent[c]) continue;
        s.ccSent[c] = value;
        s.ccWait[c] = kCcGapFrames;
        send(s.ports, static_cast<uint8_t>(0xB0 | s.channel), static_cast<uint8_t>(s.cc[c]), value, frames - 1);
    }
}

inline bool setParam(NodeInstance &inst, const char *name, float value)
{
    auto &s = inst.midiOut;
    const int number = static_cast<int>(lroundf(value));
    if (strcmp(name, "channel") == 0) s.channel = static_cast<uint8_t>((number < 1 ? 1 : number > 16 ? 16 : number) - 1);
    else if (strcmp(name, "target") == 0) // 0 = all, 1 = USB device, 2 = Bluetooth, 3 = computer
        s.ports = number >= 1 && number <= 3 ? static_cast<uint8_t>(1u << (number - 1)) : synth::kAllMidiPorts;
    else if (strcmp(name, "cc1") == 0 || strcmp(name, "cc2") == 0)
    {
        const int c = name[2] - '1';
        s.cc[c] = static_cast<int8_t>(number < 0 || number > 127 ? -1 : number);
    }
    else return false;
    s.ccSent[0] = s.ccSent[1] = -1; // tell the new receiver where the controllers are
    return true;
}

inline void build(NodeInstance &inst, const WidgetParams &p)
{
    setParam(inst, "channel", p.midiOutChannel);
    setParam(inst, "target", p.midiOutTarget);
    setParam(inst, "cc1", p.midiOutCc1);
    setParam(inst, "cc2", p.midiOutCc2);
}

inline void parsePreset(cJSON *p, WidgetParams &out)
{
    out.midiOutChannel = presetparser::getFloat(p, "channel", 1.0f);
    out.midiOutTarget = presetparser::getFloat(p, "target", 0.0f);
    out.midiOutCc1 = presetparser::getFloat(p, "cc1", 1.0f);
    out.midiOutCc2 = presetparser::getFloat(p, "cc2", 74.0f);
}

} // namespace nodes::midiout
