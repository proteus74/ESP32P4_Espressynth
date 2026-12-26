// Runs the logic of the rotary encoders, buttons and pots natively (Panel.h) and what they do to a patch
// (PanelEvents.h, with a minimal graph around the real Knob and Button states).
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const engine = path.join(root, "main/audio/engine");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-panel-"));
for (const file of ["Panel.h", "PanelEvents.h"]) copyFileSync(path.join(engine, file), path.join(directory, file));
const struct = (file, name) => {
  const source = readFileSync(path.join(engine, "nodes", file), "utf8").replaceAll("\r\n", "\n");
  const start = source.indexOf(`struct ${name}\n`);
  assert.ok(start >= 0, name);
  return source.slice(start, source.indexOf("\n};", start) + 3);
};
writeFileSync(path.join(directory, "Graph.h"), String.raw`#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
namespace synth { constexpr int kValueListMax = 16, kKnobControlMax = 16, kButtonControlMax = 16; }
constexpr uint8_t kButtonMidiCc = 0;
template <typename T> struct LayerControls {
  T items[256];
  bool resize(uint8_t, uint8_t) { return true; }
  T &operator[](size_t i) { return items[i]; }
  const T &operator[](size_t i) const { return items[i]; }
};
${["KnobControl", "KnobState"].map((name) => struct("KnobNode.h", name)).join("\n")}
${["ButtonControl", "ButtonState", "UpDownButtonState"].map((name) => struct("ButtonNode.h", name)).join("\n")}
enum class NodeType { Knob, Button, UpDownButton, Switch, OutputSwitch };
struct NodeInstance {
  KnobState *knob = nullptr; ButtonState *button = nullptr; UpDownButtonState *upDownButton = nullptr;
  struct { bool selectIn2 = false; } switchState;
  struct { bool selectOut2 = false; } outputSwitch;
};
struct WidgetSlot { char id[24]; NodeType type; uint16_t instanceBase; uint8_t panel[16]; };
struct ControlRoute { enum class Kind { Knob, KnobCc, Button, UpDownButton }; };
struct Graph {
  static constexpr uint16_t kPanelSide = 0x8000;
  WidgetSlot widgets[8] = {}; NodeInstance instances[8]; uint16_t widgetCount = 0;
  bool panelBindingsChanged = false;
  std::vector<int> changes;
  void recordControlDebug(uint16_t, uint16_t, bool) {}
  void recordChange(uint16_t w, uint16_t side) { changes.push_back(w << 16 | side); }
  uint16_t add(const char *id, NodeType type) {
    WidgetSlot &slot = widgets[widgetCount];
    strcpy(slot.id, id); slot.type = type; slot.instanceBase = widgetCount;
    return widgetCount++;
  }
};
inline void pushControlRouteValue(Graph &, uint16_t, ControlRoute::Kind, float, uint8_t = 0) {}
`);
writeFileSync(path.join(directory, "test.cpp"), String.raw`
#include <cstdio>
#include <initializer_list>
#include "PanelEvents.h"
using namespace panel;
static int failed = 0;
static void check(const char *what, bool ok) { if (!ok) { ++failed; printf("failed: %s\n", what); } }
static bool near(float a, float b, float tolerance = 0.01f) { return std::fabs(a - b) <= tolerance; }

// Contact levels of an encoder (bit 1 = A, bit 0 = B), clockwise.
static const int kClockwise[4] = {1, 0, 2, 3};
static int feed(Quadrature &q, std::initializer_list<int> states, int pulses = 4) {
  int sum = 0;
  for (int s : states) sum += q.sample(s >> 1, s & 1, pulses);
  return sum;
}
static int turn(Quadrature &q, int steps, int pulses, bool bounce) {
  static int at = 3;
  int sum = 0;
  for (int i = 0; i < std::abs(steps); ++i) {
    const int before = at;
    int next = 0;
    if (steps > 0) { for (int k = 0; k < 4; ++k) if (kClockwise[k] == at) next = kClockwise[(k + 1) & 3]; }
    else { for (int k = 0; k < 4; ++k) if (kClockwise[k] == at) next = kClockwise[(k + 3) & 3]; }
    if (bounce) sum += feed(q, {next, before, next, before, before, next, before}, pulses);
    sum += feed(q, {next, next}, pulses);
    at = next;
  }
  return sum;
}

int main() {
  for (const bool bounce : {false, true}) {
    Quadrature q; feed(q, {3});
    check("100 detents right", turn(q, 400, 4, bounce) == 100);
    check("100 detents left", turn(q, -400, 4, bounce) == -100);
    Quadrature two; feed(two, {3}, 2);
    check("2 pulses per detent", turn(two, 40, 2, false) == 20 && turn(two, -40, 2, false) == -20);
    Quadrature one; feed(one, {3}, 1);
    check("1 pulse per detent", turn(one, 40, 1, false) == 40 && turn(one, -40, 1, false) == -40);
  }
  {
    Quadrature q; feed(q, {3});
    check("half a detent and back", feed(q, {1, 0, 1, 3}) == 0 && feed(q, {1, 0, 2, 3}) == 1);
    check("one missed state still counts", feed(q, {0, 2, 3}) == 1);
    check("then in step again", feed(q, {1, 0, 2, 3}) == 1 && feed(q, {2, 0, 1, 3}) == -1);
  }
  {
    Debounce d; int edges = 0; bool was = false;
    for (int i = 0; i < 200; ++i) {
      d.sample(i < 20 ? i % 3 == 0 : i < 100 ? true : i < 120 ? i % 2 == 0 : false);
      if (d.pressed() != was) { was = !was; ++edges; }
    }
    check("one press and one release", edges == 2 && !d.pressed());
  }
  {
    check("acceleration range", near(acceleration(3), 1) && near(acceleration(70), 8) && near(acceleration(500), 8));
    Accelerator a; uint32_t now = 1000; float f = 0;
    a.factor(1, now);
    for (int i = 0; i < 5; ++i) f = a.factor(1, now += 200);
    check("slow turning is exact", f == 1.0f);
    for (int i = 0; i < 5; ++i) f = a.factor(1, now += 10);
    check("fast turning goes further", f > 7.0f);
    check("not after a change of direction", a.factor(-1, now += 10) == 1.0f);
  }
  {
    check("end stops", potPosition(0.01f, 0, 1, false) == 0 && potPosition(0.99f, 0, 1, false) == kMax);
    check("middle", near(potPosition(0.5f, 0, 1, false), 63.5f) && near(potPosition(0.5f, 0, 1, true), 63.5f));
    check("inverted", potPosition(0.0f, 0, 1, true) == kMax);
    check("calibrated", potPosition(0.1f, 0.1f, 0.9f, false) == 0 && potPosition(0.9f, 0.1f, 0.9f, false) == kMax);
    PotFilter p; uint32_t now = 0; int sent = 0; unsigned random = 1;
    check("power-up is no movement", !p.feed(50, now));
    for (int i = 0; i < 6000; ++i) {
      random = random * 1103515245u + 12345u;
      sent += p.feed(50 + (static_cast<float>(random >> 16 & 255) / 255.0f - 0.5f) * 2.0f, now += 10);
    }
    check("a resting pot is silent for a minute", sent == 0);
    int slow = 0;
    for (float at = 50; at < 53; at += 0.02f) slow += p.feed(at, now += 10);
    check("a slow turn is followed", slow > 5 && near(p.position(), 53, 0.7f));
    int ticks = 0;
    while (p.position() < 79 && ticks < 50) { p.feed(80, now += 10); ++ticks; }
    check("a movement arrives within 30 ms", ticks <= 3);
    for (int i = 0; i < 100; ++i) p.feed(127, now += 10);
    check("reaches the top", p.position() == 127.0f);
    for (int i = 0; i < 100; ++i) p.feed(0, now += 10);
    check("reaches the bottom", p.position() == 0.0f);
  }
  check("takeover", pickup(20, 25, 80) == 1 && pickup(90, 85, 40) == -1 && pickup(75, 90, 80) == 0 && pickup(80, 100, 80) == 0 && pickup(60, 79, 80) == 0);
  {
    Placed p[] = {{300, 12, 40, 1}, {10, 100, 40, 2}, {10, 20, 40, 0}, {200, 90, 40, 3}};
    sortReadingOrder(p, 4);
    check("reading order", p[0].item == 0 && p[1].item == 1 && p[2].item == 2 && p[3].item == 3);
  }

  static Graph g;
  static KnobState knob; static ButtonState button; static UpDownButtonState ud;
  knob.count = 3; knob.layerCount = 2; button.count = 2;
  ud.currentValue = 5;
  const uint16_t k = g.add("knob_1", NodeType::Knob), b = g.add("button_1", NodeType::Button), u = g.add("ud_1", NodeType::UpDownButton),
                 s = g.add("switch_1", NodeType::Switch), o = g.add("out_1", NodeType::OutputSwitch);
  g.instances[k].knob = &knob; g.instances[b].button = &button; g.instances[u].upDownButton = &ud;
  Page page;
  for (uint8_t i = 0; i < 3; ++i) page.add("knob_1", i, false);
  page.add("button_1", 0, true); page.add("button_1", 1, true);
  Assignment a; int direction = 9, touched = 0;
  const auto report = [&](uint16_t, uint8_t, int d) { direction = d; ++touched; };
  const auto send = [&](Event::Type type, uint8_t element, int detents, float value, float before = 0, bool resets = false) {
    touched = 0; direction = 9;
    applyEvent(g, Event{type, element, static_cast<int8_t>(detents), value, before}, resets, a, report);
  };
  g.widgets[k].panel[0] = 2; // Panel 2 has learned the first Knob control
  assignPage(g, page, 0x000F, 0x0030, a);
  check("page order skips learned ones", !strcmp(a.turn[0].widget, "knob_1") && a.turn[0].index == 1 && a.turn[1].widget[0] == 0 && a.turn[2].index == 2 && a.turn[3].widget[0] == 0);
  check("buttons of the page", !strcmp(a.press[4].widget, "button_1") && a.press[4].index == 0 && a.press[5].index == 1);

  knob.controls[0].raw = 60; rememberSaved(g);
  send(Event::Turn, 1, 3, 3);
  check("learned encoder", near(knob.controls[0].raw, 63) && touched == 1 && near(knob.controls[0].currentValue, 63 * 10.0f / 127));
  send(Event::Turn, 1, 1, 0.1f);
  check("tenth of a step", near(knob.controls[0].raw, 63.1f, 0.001f));
  send(Event::Press, 1, 0, 0, 0, true); send(Event::Release, 1, 0, 0, 0, true);
  check("push restores the saved value", near(knob.controls[0].raw, 60));
  send(Event::Turn, 1, 100, 500);
  check("upper limit", knob.controls[0].raw == 127);
  send(Event::Turn, 0, 2, 2);
  check("unbound encoder moves the page", near(knob.controls[1].raw, 2) && touched == 1);
  knob.activeLayer = 1;
  send(Event::Turn, 0, 4, 4);
  check("active layer", near(knob.controls[KnobState::controlIndex(1, 1)].raw, 4) && near(knob.controls[1].raw, 2));
  knob.activeLayer = 0;
  knob.controls[2].raw = 80;
  send(Event::Position, 2, 0, 30, 20);
  check("pot below the value", knob.controls[2].raw == 80 && direction == 1);
  send(Event::Position, 2, 0, 90, 30);
  check("pot takes over", knob.controls[2].raw == 90 && direction == 0);
  knob.controls[1].valueListCount = 4;
  for (int i = 0; i < 4; ++i) knob.controls[1].valueList[i] = static_cast<float>(i);
  send(Event::Turn, 0, 1, 8);
  check("one detent = one entry", knob.controls[1].currentValue == 1);
  send(Event::Turn, 0, -5, -5);
  check("first entry", knob.controls[1].currentValue == 0);

  send(Event::Press, 4, 0, 0); check("button down", button.controls[0].wasAbove);
  send(Event::Release, 4, 0, 0); check("button up", !button.controls[0].wasAbove);
  button.controls[1].switchMode = true;
  send(Event::Press, 5, 0, 0); send(Event::Release, 5, 0, 0);
  check("latching button", button.controls[1].wasAbove);

  g.widgets[u].panel[kUpDownTurn] = 7; g.widgets[u].panel[kUpDownUp] = 8; g.widgets[u].panel[kUpDownDown] = 9;
  send(Event::Turn, 6, 2, 16); check("up/down by turning", ud.currentValue == 7);
  send(Event::Press, 7, 0, 0); send(Event::Release, 7, 0, 0); check("up", ud.currentValue == 8);
  send(Event::Press, 8, 0, 0); send(Event::Release, 8, 0, 0); check("down", ud.currentValue == 7);
  g.widgets[s].panel[0] = 8; g.widgets[o].panel[0] = 8;
  send(Event::Press, 7, 0, 0); send(Event::Release, 7, 0, 0);
  check("one element moves several controls", ud.currentValue == 8 && g.instances[s].switchState.selectIn2 && g.instances[o].outputSwitch.selectOut2 && touched == 0);
  uint16_t turning, pressing;
  boundElements(g, turning, pressing);
  check("bound elements", turning == (1 << 1 | 1 << 6) && pressing == (1 << 7 | 1 << 8));
  unbind(g, 8);
  boundElements(g, turning, pressing);
  check("unbind", pressing == 1 << 8 && g.changes.size() == 3 && g.panelBindingsChanged);
  return failed;
}
`);

function run(command, args) {
  const result = spawnSync(command, args, { cwd: directory, encoding: "utf8", windowsVerbatimArguments: command === "cmd.exe", timeout: 60000 });
  assert.equal(result.status, 0, result.stdout + result.stderr);
  return result.stdout;
}
if (process.platform === "win32") {
  const vswhere = path.join(process.env["ProgramFiles(x86)"], "Microsoft Visual Studio/Installer/vswhere.exe");
  const installation = run(vswhere, ["-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"]).trim();
  run("cmd.exe", ["/d", "/c", `call "${path.join(installation, "VC/Auxiliary/Build/vcvars64.bat")}" >nul && cl /nologo /O2 /EHsc /std:c++17 /DNOMINMAX /I. /Fe:test.exe test.cpp`]);
  process.stdout.write(run(path.join(directory, "test.exe"), []));
} else {
  run(process.env.CXX || "c++", ["-O2", "-std=c++17", "-I.", "test.cpp", "-o", "test"]);
  process.stdout.write(run(path.join(directory, "test"), []));
}
rmSync(directory, { recursive: true, force: true });
console.log("PASS panel: encoder, button, pot, takeover, page order, learned controls");
