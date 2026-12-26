#pragma once

#include "features/synth/KnobActivity.h"
#include "features/synth/WidgetView.h"
#include "nodes/AdsrNode.h"
#include "nodes/DrumSequencerNode.h"
#include "nodes/DxEnvelopeNode.h"
#include "nodes/StepArpeggiatorNode.h"

inline bool isEnvelopeShapeParameter(NodeType type, const char *name)
{
    if (name == nullptr) return false;
    if (type == NodeType::Adsr)
        return strncmp(name, "attack", 6) == 0 || strncmp(name, "decay", 5) == 0 ||
               strcmp(name, "sustain") == 0 || strncmp(name, "release", 7) == 0 ||
               strcmp(name, "att") == 0 || strcmp(name, "dec") == 0 ||
               strcmp(name, "sus") == 0 || strcmp(name, "rel") == 0;
    if (type == NodeType::DxEnvelope)
        return nodes::dxenvelope::parameterIndex(name, "level") >= 0 ||
               (strncmp(name, "time", 4) == 0 && name[4] >= '1' && name[4] <= '4');
    return false;
}

// Read effective parameters without configuring or advancing the audio scheduler.
// Idle voices may not have rendered since a scalar control change.
// setTimes: a DX envelope's own times as set, not as shortened by "rateScale".
inline void fillEnvelopeView(WidgetView &view, const NodeInstance &inst, bool setTimes)
{
    using namespace noderender;
    view.kind = WidgetView::Envelope;
    view.adsr = inst.type == NodeType::Adsr;
    auto sample = [&](int port) {
        return (inst.audioConnectedPortMask & synth::portBit(port)) != 0
                   ? portSample(inst, port, 0) : inst.controlValue[port];
    };
    const auto lock = [&](int point, int port) {
        if (portIsFed(inst, port)) view.wired |= static_cast<uint16_t>(1u << point);
    };
    if (view.adsr)
    {
        const auto &s = *inst.adsr;
        view.timeMax[0] = s.attackMaxSeconds; view.timeMax[1] = s.decayMaxSeconds;
        view.timeMax[2] = s.releaseMaxSeconds;
        view.time[0] = portIsFed(inst, 0) ? cv::cvToEnvelopeSeconds(sample(0), view.timeMax[0], s.attackLog) : s.ramp.attackSec();
        view.time[1] = portIsFed(inst, 1) ? cv::cvToEnvelopeSeconds(sample(1), view.timeMax[1], s.decayLog) : s.ramp.decaySec();
        view.time[2] = portIsFed(inst, 3) ? cv::cvToEnvelopeSeconds(sample(3), view.timeMax[2], s.releaseLog) : s.ramp.releaseSec();
        view.level[0] = 10;
        view.level[1] = portIsFed(inst, 2) ? sample(2) : s.ramp.sustainLevel() * 10;
        lock(0, 0); lock(1, 1); lock(1, 2); lock(2, 3);
    }
    else
    {
        const auto &s = *inst.dxEnvelope;
        for (int i = 0; i < 4; ++i)
        {
            view.timeMax[i] = s.timeMaxSeconds[i];
            view.time[i] = portIsFed(inst, i + 4) ? cv::cvToEnvelopeSeconds(sample(i + 4), view.timeMax[i], s.timeLog[i])
                           : setTimes ? s.baseTimes[i] : s.scheduler.time(i);
            view.level[i] = portIsFed(inst, i) ? sample(i) : s.scheduler.level(i);
            lock(i, i); lock(i, i + 4);
        }
    }
    view.updatePoints();
}

inline void fillEnvelopeActivity(KnobActivity &activity, const NodeInstance &inst)
{
    WidgetView view{};
    fillEnvelopeView(view, inst, false);
    activity.isEnvelope = true;
    for (int i = 0; i < 6; ++i) activity.envelope[i] = {view.point[i].x, view.point[i].y};
}

// The note whose way through the envelope the display follows: of the held ones the first
// played, else the one released last. `at` maps an instance to its scheduler.
template <typename Scheduler>
void fillLivePosition(WidgetView &view, const NodeInstance *instances, uint16_t count, Scheduler at)
{
    const auto *followed = &at(instances[0]);
    for (uint16_t i = 1; i < count; ++i)
    {
        const auto &voice = at(instances[i]);
        if (!voice.isSounding() || (followed->isHeld() && !voice.isHeld())) continue;
        const bool first = voice.gateNumber() < followed->gateNumber();
        if (!followed->isSounding() || voice.isHeld() != followed->isHeld() || first == voice.isHeld()) followed = &voice;
    }
    const EnvelopePosition position = followed->position();
    view.liveSegment = position.segment;
    view.liveProgress = static_cast<uint16_t>(position.progress * 1000.0f);
}

// The sequencer or envelope widget as the touch display shows it (render task).
// `instances`: one per voice, or a single one.
inline void fillWidgetView(WidgetView &view, const NodeInstance *instances, uint16_t count)
{
    using noderender::portIsFed;
    const NodeInstance &inst = instances[0];
    if (inst.type == NodeType::Adsr || inst.type == NodeType::DxEnvelope)
    {
        fillEnvelopeView(view, inst, true);
        if (view.adsr)
            fillLivePosition(view, instances, count, [](const NodeInstance &voice) -> const auto & { return voice.adsr->ramp; });
        else
            fillLivePosition(view, instances, count, [](const NodeInstance &voice) -> const auto & { return voice.dxEnvelope->scheduler; });
    }
    else if (inst.type == NodeType::DrumSequencer)
    {
        const auto &s = *inst.drumSequencer;
        view.kind = WidgetView::Grid;
        view.pattern = s.activePattern;
        view.steps = s.stepCount;
        view.tracks = s.trackCount;
        view.playing = s.playedStep;
        static_assert(sizeof(view.active) == sizeof(s.patterns[0].active) &&
                      sizeof(view.velocity) == sizeof(s.patterns[0].velocity));
        memcpy(view.active, s.patterns[s.activePattern].active, sizeof(view.active));
        memcpy(view.velocity, s.patterns[s.activePattern].velocity, sizeof(view.velocity));
    }
    else if (inst.type == NodeType::StepArpeggiator)
    {
        const auto &s = *inst.stepArp;
        view.kind = WidgetView::Steps;
        view.pattern = s.activePattern;
        view.steps = s.stepCount;
        view.playing = s.playedStep;
        view.snapToSemitones = s.snapToSemitones;
        view.skipOnC0 = s.skipOnC0;
        view.pitchWired = portIsFed(inst, nodes::steparp::kPitchPort);
        view.maxSemitones = s.maxSemitoneOffset;
        for (uint8_t i = 0; i < s.stepCount; ++i)
        {
            view.volts[i] = nodes::steparp::stepCv(inst, s, i, 0);
            if (portIsFed(inst, nodes::steparp::kStep1Port + i)) view.wired |= static_cast<uint16_t>(1u << i);
        }
    }
}
