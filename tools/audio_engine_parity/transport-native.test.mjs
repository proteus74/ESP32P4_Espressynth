// Runs the transport (Transport.h) natively: grid and outgoing clock at the own tempo, start and stop, and
// following an incoming clock with jitter, a tempo jump and a gap.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-transport-"));
copyFileSync(path.join(root, "main/audio/engine/Transport.h"), path.join(directory, "Transport.h"));
writeFileSync(path.join(directory, "test.cpp"), `#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "Transport.h"
using synth::Transport;
static int failed = 0;
static void check(const char *what, bool ok, double value = 0) { if (!ok) { ++failed; printf("failed: %s (%f)\\n", what, value); } }
constexpr double kRate = 44100.0; constexpr int kFrames = 128;
struct Event { uint8_t status; int64_t us; };
struct Rig {
  Transport t{44100.0f};
  long block = 0;
  std::vector<double> lines, clocks, starts, stops, risings;
  bool wasRunning = false;
  double blockJitterUs = 0;
  std::vector<Event> in; size_t next = 0;
  double now() const { return block * kFrames / kRate; }
  void run(double seconds, bool external, float bpm) {
    for (const double end = now() + seconds; now() < end; ++block) {
      const double at = now();
      const int64_t us = 1000000 + (int64_t)(at * 1e6 + blockJitterUs * (rand() / (double)RAND_MAX - 0.5));
      t.beginBlock(us, kFrames, external, bpm);
      while (next < in.size() && in[next].us <= us) { t.clockIn(in[next].status, in[next].us); ++next; }
      t.finishBlock();
      if (t.grid().running && !wasRunning) risings.push_back(at);
      wasRunning = t.grid().running;
      if (t.grid().active && t.grid().lineSample >= 0) lines.push_back(at + t.grid().lineSample / kRate);
      check("line inside the block", t.grid().lineSample < kFrames);
      for (size_t i = 0; i < t.outputCount(); ++i) {
        const auto o = t.outputs()[i];
        (o.status == 0xF8 ? clocks : o.status == 0xFA ? starts : stops).push_back(at + o.sample / kRate);
      }
    }
  }
  void clear() { lines.clear(); clocks.clear(); starts.clear(); stops.clear(); risings.clear(); }
};

int main() {
  { // Own tempo: 120 BPM = 8 steps and 48 clocks per second, all from one position.
    Rig r; r.run(1.0, false, 120);
    check("no grid while stopped", r.lines.empty());
    check("clock runs while stopped", std::abs((int)r.clocks.size() - 48) <= 1, r.clocks.size());
    r.clear(); r.t.requestRun(true); r.run(600.0, false, 120);
    check("one start", r.starts.size() == 1 && r.risings.size() == 1);
    check("step one with the start", r.lines[0] == r.starts[0] && r.clocks[0] == r.starts[0]);
    double worst = 0;
    for (size_t i = 0; i < r.lines.size(); ++i) worst = std::max(worst, std::fabs(r.lines[i] - r.lines[0] - i * 0.125));
    check("no drift in ten minutes", worst < 0.0001, worst);
    for (size_t i = 0; i < r.lines.size(); ++i) check("every sixth clock is a step", r.clocks[i * 6] == r.lines[i]);
    r.clear(); r.t.requestRun(true); r.run(1.0, false, 120);
    check("start while running begins again", r.risings.size() == 1 && r.starts.size() == 1 && r.lines[0] == r.risings[0]);
    r.clear(); r.t.requestRun(false); r.run(1.0, false, 120);
    check("stop", r.stops.size() == 1 && r.lines.empty() && !r.t.running() && r.clocks.size() >= 47);
    r.clear(); r.run(1.0, false, 0);
    check("tempo 0 sends nothing", r.clocks.empty());
  }
  { // Incoming clock at 133.3 BPM with +-1 ms of jitter, on blocks that start up to 1 ms off.
    Rig r; r.blockJitterUs = 2000; const double tick = 60.0 / 133.3 / 24;
    r.in.push_back({0xFA, 1000000 + 500000 - 1000});
    std::vector<double> sent;
    for (int i = 0; i < 24 * 4 * 40; ++i) {
      sent.push_back(0.5 + i * tick);
      r.in.push_back({0xF8, 1000000 + (int64_t)((sent.back() + 0.002 * (rand() / (double)RAND_MAX - 0.5)) * 1e6)});
    }
    const double last = sent.back();
    r.run(last, true, 90);
    check("runs", r.t.running() && r.t.clockPresent() && r.risings.size() == 1);
    check("sends no clock of its own", r.clocks.empty() && r.starts.empty());
    check("tempo shown", std::fabs(r.t.externalBpm() - 133.3) < 0.15, r.t.externalBpm());
    check("every step once", std::abs((int)r.lines.size() - 24 * 4 * 40 / 6) <= 1, r.lines.size());
    double worst = 0, mean = 0; int n = 0;
    for (size_t i = 16; i < r.lines.size(); ++i, ++n) mean += r.lines[i] - sent[i * 6];
    mean /= n;
    for (size_t i = 16; i < r.lines.size(); ++i) worst = std::max(worst, std::fabs(r.lines[i] - sent[i * 6] - mean));
    printf("follow: offset %.2f ms, worst deviation %.2f ms\\n", mean * 1000, worst * 1000);
    check("steady", worst < 0.0015, worst); check("offset below a block and a half", std::fabs(mean) < 0.0045, mean);

    // The clock disappears: tempo and run stay. A start by hand joins the grid.
    r.clear(); r.run(4.0, true, 90);
    check("clock lost", !r.t.clockPresent() && r.t.running());
    check("goes on at the last tempo", std::abs((int)r.lines.size() - (int)(4.0 / tick / 6)) <= 1, r.lines.size());
    // It comes back at another tempo, then jumps.
    r.in.clear(); r.next = 0; r.clear(); double at = r.now() + 0.1; const double begin = at;
    for (int i = 0; i < 480; ++i) { r.in.push_back({0xF8, 1000000 + (int64_t)(at * 1e6)}); at += (i < 240 ? 60.0 / 100 : 60.0 / 170) / 24; }
    r.run(at - begin, true, 90);
    check("new tempo", std::fabs(r.t.externalBpm() - 170) < 0.3, r.t.externalBpm());
    check("steps through a tempo jump", std::abs((int)r.lines.size() - 81) <= 2, r.lines.size());
    r.in.push_back({0xFC, 1000000 + (int64_t)(r.now() * 1e6)}); r.run(0.1, true, 90);
    check("stopped from outside", !r.t.running());
    r.clear(); r.run(0.1, false, 90); check("back to the own tempo", !r.t.external() && !r.clocks.empty());
  }
  { // Continue acts like start, also while running, and a sender without clock still starts.
    Rig r; const double tick = 60.0 / 120 / 24;
    for (int i = 0; i < 24 * 8; ++i) {
      if (i == 0 || i == 100) r.in.push_back({(uint8_t)(i ? 0xFB : 0xFA), 1000000 + (int64_t)((0.1 + (i - 0.5) * tick) * 1e6)});
      r.in.push_back({0xF8, 1000000 + (int64_t)((0.1 + i * tick) * 1e6)});
    }
    r.run(0.1 + 24 * 8 * tick, true, 120);
    check("two starts", r.risings.size() == 2, r.risings.size());
    const double second = 0.1 + 100 * tick;
    int near = 0; for (double l : r.lines) if (l > second - 0.001 && l < second + 0.02) ++near;
    check("step one again, once", near == 1, near);
    Rig s; s.in.push_back({0xFA, 1100000}); s.run(1.0, true, 120);
    check("start without clock", s.risings.size() == 1 && s.lines.size() >= 4 && !s.t.clockPresent());
  }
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
  run("cmd.exe", ["/d", "/c", `call "${path.join(installation, "VC/Auxiliary/Build/vcvars64.bat")}" >nul && cl /nologo /O2 /EHsc /std:c++17 /I. /Fe:test.exe test.cpp`]);
  process.stdout.write(run(path.join(directory, "test.exe"), []));
} else {
  run(process.env.CXX || "c++", ["-O2", "-std=c++17", "-I.", "test.cpp", "-o", "test"]);
  process.stdout.write(run(path.join(directory, "test"), []));
}
rmSync(directory, { recursive: true, force: true });
console.log("PASS transport: own tempo, start and stop, incoming clock with jitter, gap and tempo jump");
