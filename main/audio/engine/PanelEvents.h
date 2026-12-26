#pragma once

#include <cmath>

#include "Graph.h"
#include "Panel.h"

// Applies what happens on the panel (Panel.h) to the patch, next to Graph::handleMidiEvent. WidgetSlot::panel holds
// the learned elements; an element without one moves a control of the page shown on the display (Assignment).
namespace panel
{

// Up/Down button: what each entry of WidgetSlot::panel does.
enum UpDownSlot : uint8_t { kUpDownTurn, kUpDownUp, kUpDownDown };

namespace detail
{
inline void setKnob(Graph &g, uint16_t w, uint8_t index, float raw)
{
    KnobControl &k = g.instances[g.widgets[w].instanceBase].knob->controls[index];
    k.raw = roundf(std::clamp(raw, 0.0f, kMax) * 100.0f) / 100.0f; // keeps the journal and the browser short
    k.currentValue = k.mappedValue();
    pushControlRouteValue(g, w, ControlRoute::Kind::Knob, k.currentValue, index);
    pushControlRouteValue(g, w, ControlRoute::Kind::KnobCc, k.raw, index);
    g.recordControlDebug(w, index, true);
}

template <typename Report>
void moveKnob(Graph &g, uint16_t w, uint8_t knobIndex, const Event &event, Report &report)
{
    const KnobState &knob = *g.instances[g.widgets[w].instanceBase].knob;
    if (knobIndex >= knob.count) return;
    const uint8_t index = KnobState::controlIndex(knobIndex, knob.activeLayer);
    const KnobControl &k = knob.controls[index];
    if (event.type == Event::Position)
    {
        if (const int direction = pickup(event.before, event.value, k.raw)) return report(w, index, direction);
        setKnob(g, w, index, event.value);
    }
    else if (k.valueListCount >= 2)
    {
        // One detent = one entry, in the middle of the entry's range.
        const float width = 128.0f / static_cast<float>(k.valueListCount);
        const int entry = std::clamp(static_cast<int>(k.raw / width) + event.detents, 0, k.valueListCount - 1);
        setKnob(g, w, index, (static_cast<float>(entry) + 0.5f) * width);
    }
    else setKnob(g, w, index, k.raw + event.value);
    report(w, index, 0);
}

inline void resetKnob(Graph &g, uint16_t w, uint8_t knobIndex, uint8_t &index)
{
    const KnobState &knob = *g.instances[g.widgets[w].instanceBase].knob;
    index = KnobState::controlIndex(knobIndex, knob.activeLayer);
    setKnob(g, w, index, knob.controls[index].savedRaw);
}

template <typename Report>
void pressButton(Graph &g, uint16_t w, uint8_t buttonIndex, bool pressed, Report &report)
{
    ButtonState &button = *g.instances[g.widgets[w].instanceBase].button;
    if (buttonIndex >= button.count) return;
    const uint8_t index = ButtonState::controlIndex(buttonIndex, button.activeLayer);
    ButtonControl &control = button.controls[index];
    control.press(pressed, control.switchMode);
    control.currentValue = control.currentOutput();
    pushControlRouteValue(g, w, ControlRoute::Kind::Button, control.currentValue, index);
    g.recordControlDebug(w, index, true);
    report(w, index, 0);
}

template <typename Report>
void stepUpDown(Graph &g, uint16_t w, int steps, Report &report)
{
    UpDownButtonState &ud = *g.instances[g.widgets[w].instanceBase].upDownButton;
    ud.move(steps);
    pushControlRouteValue(g, w, ControlRoute::Kind::UpDownButton, ud.currentOutput());
    g.recordControlDebug(w, 0, true);
    report(w, 0, 0);
}

inline int findWidget(const Graph &g, const char *id)
{
    for (uint16_t w = 0; w < g.widgetCount; ++w)
        if (strcmp(g.widgets[w].id, id) == 0) return w;
    return -1;
}
} // namespace detail

// Which elements the preset uses, one bit each. A press on an encoder counts separately from turning it.
inline void boundElements(const Graph &g, uint16_t &turn, uint16_t &press)
{
    turn = press = 0;
    for (uint16_t w = 0; w < g.widgetCount; ++w)
    {
        const WidgetSlot &slot = g.widgets[w];
        for (uint8_t i = 0; i < kElements; ++i)
        {
            if (slot.panel[i] == 0) continue;
            const bool turns = slot.type == NodeType::Knob || (slot.type == NodeType::UpDownButton && i == kUpDownTurn);
            (turns ? turn : press) |= static_cast<uint16_t>(1u << (slot.panel[i] - 1));
        }
    }
}

inline void assignPage(const Graph &g, const Page &page, uint16_t turnFree, uint16_t pressFree, Assignment &out)
{
    uint16_t turn, press;
    boundElements(g, turn, press);
    assignPage(page, turnFree & ~turn, pressFree & ~press, [&g](const char *widget, uint8_t index) {
        const int w = detail::findWidget(g, widget);
        return w < 0 || index >= kElements || g.widgets[w].panel[index] != 0;
    }, out);
}

// `resets`: a push of this element puts what it turns back to the saved value, unless the push was learned.
// report(widget, control index, direction) is called for everything touched; direction != 0: a pot that has not reached
// the value yet (see pickup()).
template <typename Report>
void applyEvent(Graph &g, const Event &event, bool resets, const Assignment &page, Report report)
{
    const uint8_t number = static_cast<uint8_t>(event.element + 1);
    const bool push = event.type == Event::Press || event.type == Event::Release;
    const bool down = event.type == Event::Press;
    bool bound = false, turnsPreset = false;
    for (uint16_t w = 0; w < g.widgetCount; ++w)
    {
        const WidgetSlot &slot = g.widgets[w];
        NodeInstance &inst = g.instances[slot.instanceBase];
        for (uint8_t i = 0; i < kElements; ++i)
        {
            if (slot.panel[i] != number) continue;
            if (slot.type == NodeType::Knob)
            {
                turnsPreset = true;
                if (push) continue;
                detail::moveKnob(g, w, i, event, report);
            }
            else if (slot.type == NodeType::UpDownButton && i == kUpDownTurn)
            {
                turnsPreset = true;
                if (push) continue;
                if (event.type == Event::Turn) detail::stepUpDown(g, w, event.detents, report);
            }
            else if (!push) continue;
            else if (slot.type == NodeType::Button) detail::pressButton(g, w, i, down, report);
            else if (slot.type == NodeType::UpDownButton)
            {
                if (down) detail::stepUpDown(g, w, i == kUpDownUp ? 1 : -1, report);
            }
            else if (down && (slot.type == NodeType::Switch || slot.type == NodeType::OutputSwitch))
            {
                bool &second = slot.type == NodeType::Switch ? inst.switchState.selectIn2 : inst.outputSwitch.selectOut2;
                second = !second;
                g.recordControlDebug(w, 0, true);
                report(w, 0, 0);
            }
            bound = true;
        }
    }
    if (bound) return;

    if (push && resets)
    {
        if (!down) return;
        uint8_t index;
        for (uint16_t w = 0; w < g.widgetCount && turnsPreset; ++w)
        {
            if (g.widgets[w].type != NodeType::Knob) continue;
            for (uint8_t i = 0; i < g.instances[g.widgets[w].instanceBase].knob->count; ++i)
            {
                if (g.widgets[w].panel[i] != number) continue;
                detail::resetKnob(g, w, i, index);
                report(w, index, 0);
            }
        }
        if (turnsPreset) return;
    }
    const Assignment::Target &target = (push && !resets ? page.press : page.turn)[event.element];
    const int w = target.widget[0] != '\0' ? detail::findWidget(g, target.widget) : -1;
    if (w < 0) return;
    const NodeInstance &inst = g.instances[g.widgets[w].instanceBase];
    if (g.widgets[w].type == NodeType::Button && push) detail::pressButton(g, static_cast<uint16_t>(w), target.index, down, report);
    if (g.widgets[w].type != NodeType::Knob || target.index >= inst.knob->count) return;
    if (!push) detail::moveKnob(g, static_cast<uint16_t>(w), target.index, event, report);
    else
    {
        uint8_t index;
        detail::resetKnob(g, static_cast<uint16_t>(w), target.index, index);
        report(static_cast<uint16_t>(w), index, 0);
    }
}

// The element moves nothing in this preset any more.
inline void unbind(Graph &g, int number)
{
    if (number < 1 || number > kElements) return;
    for (uint16_t w = 0; w < g.widgetCount; ++w)
        for (uint8_t i = 0; i < kElements; ++i)
        {
            if (g.widgets[w].panel[i] != number) continue;
            g.widgets[w].panel[i] = 0;
            g.panelBindingsChanged = true;
            g.recordChange(w, static_cast<uint16_t>(Graph::kPanelSide | i));
        }
}

// What a push on an encoder goes back to.
inline void rememberSaved(Graph &g)
{
    for (uint16_t w = 0; w < g.widgetCount; ++w)
    {
        if (g.widgets[w].type != NodeType::Knob) continue;
        KnobState &knob = *g.instances[g.widgets[w].instanceBase].knob;
        for (uint8_t layer = 0; layer < knob.layerCount; ++layer)
            for (uint8_t i = 0; i < knob.count; ++i)
            {
                KnobControl &control = knob.controls[KnobState::controlIndex(i, layer)];
                control.savedRaw = control.raw;
            }
    }
}

} // namespace panel
