// Runs the BLE-MIDI packet decoder (ble_midi_parser.hpp) and the decoder of a MIDI byte stream (midi_stream.hpp)
// natively: running status with and without timestamps, real-time bytes in between, system exclusive over several
// packets, packets that end inside a message.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-ble-midi-"));
copyFileSync(path.join(root, "main/features/ble/ble_midi_parser.hpp"), path.join(directory, "ble_midi_parser.hpp"));
copyFileSync(path.join(root, "main/features/midi/midi_stream.hpp"), path.join(directory, "midi_stream.hpp"));
writeFileSync(path.join(directory, "test.cpp"), `#include <cstdio>
#include <initializer_list>
#include <vector>
#include "ble_midi_parser.hpp"
#include "midi_stream.hpp"
static Feature::BLE::MidiParser parser;
static void packet(const char *name, std::initializer_list<int> bytes) {
  std::vector<uint8_t> data;
  for (int byte : bytes) data.push_back(static_cast<uint8_t>(byte));
  printf("%s", name);
  parser.parse(data.data(), data.size(), [](uint8_t s, uint8_t a, uint8_t b, uint16_t t) { printf(" %02x,%d,%d@%d", s, a, b, t); });
  printf("\\n");
}
static void stream(const char *name, std::initializer_list<int> bytes) {
  static Feature::Midi::StreamParser din;
  printf("%s", name);
  for (int byte : bytes) din.feed(static_cast<uint8_t>(byte), [](uint8_t s, uint8_t a, uint8_t b) { printf(" %02x,%d,%d", s, a, b); });
  printf("\\n");
}
int main() {
  packet("plain", {0x80, 0x80, 0x90, 60, 100});
  packet("two", {0x80, 0x80, 0x90, 60, 100, 0x81, 0x80, 60, 0});
  packet("running", {0x80, 0x80, 0x90, 60, 100, 64, 100, 67, 0});
  packet("running-timed", {0x80, 0x80, 0x90, 60, 100, 0x85, 64, 100});
  packet("realtime", {0x80, 0x80, 0x90, 60, 100, 0x81, 0xF8, 64, 100, 0x82, 0xF8, 0x82, 67, 100});
  packet("program", {0x80, 0x80, 0xC0, 5, 6, 0x81, 0xD3, 9});
  packet("time", {0x85, 0x90, 0x90, 60, 100});
  packet("time-wraps", {0x80, 0xFF, 0x90, 60, 100, 0x81, 61, 100});
  packet("sysex", {0x80, 0x80, 0xF0, 1, 2, 3, 0x80, 0xF7, 0x81, 0x90, 60, 100});
  packet("sysex-1", {0x80, 0x80, 0xF0, 60, 100, 62});
  packet("sysex-2", {0x80, 60, 100, 62, 100});
  packet("sysex-3", {0x80, 7, 0x81, 0xFA, 8, 9, 0x82, 0xF7, 0x83, 0x90, 60, 100, 62, 100});
  packet("sysex-f7-time", {0x80, 0x80, 0xF0, 1, 0xF7, 0xF7, 0xF7, 0x90, 60, 100});
  packet("sysex-open", {0x80, 0x80, 0xF0, 1, 2});
  parser.reset();
  packet("after-reset", {0x80, 60, 100, 0x80, 0x90, 61, 100});
  packet("cut-status", {0x80, 0x80, 0x90, 60});
  packet("cut-second", {0x80, 0x80, 0x90, 60, 100, 0x80, 0x90, 64});
  packet("cut-running", {0x80, 0x80, 0x90, 60, 100, 64});
  packet("cut-time", {0x80, 0x80, 0x90, 60, 100, 0x81});
  packet("only-time", {0x80, 0x80});
  packet("no-status", {0x80, 60, 100});
  packet("no-header", {0x00, 0x80, 0x90, 60, 100});
  packet("half", {0x80, 0x80, 0x90, 60, 0x81, 0x90, 64, 100});
  packet("common", {0x80, 0x80, 0xF2, 1, 2, 3, 4, 0x80, 0xF6, 0x80, 0xB0, 7, 8});
  packet("empty", {});
  stream("din", {0x90, 60, 100, 64, 0xF8, 100, 0x80, 60, 0});
  stream("din-sysex", {0xF0, 1, 2, 0xF8, 3, 0xF7, 60, 100, 0xC1, 5, 6});
  stream("din-common", {0xF2, 1, 2, 3, 4, 0xF1, 9, 0xB0, 1});
  stream("din-rest", {2, 3, 4});
}
`);
function run(command, args) {
  const result = spawnSync(command, args, { cwd: directory, encoding: "utf8", windowsVerbatimArguments: command === "cmd.exe", timeout: 60000 });
  assert.equal(result.status, 0, result.stdout + result.stderr);
  return result.stdout;
}
let output;
if (process.platform === "win32") {
  const vswhere = path.join(process.env["ProgramFiles(x86)"], "Microsoft Visual Studio/Installer/vswhere.exe");
  const installation = run(vswhere, ["-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"]).trim();
  run("cmd.exe", ["/d", "/c", `call "${path.join(installation, "VC/Auxiliary/Build/vcvars64.bat")}" >nul && cl /nologo /O2 /EHsc /std:c++17 /I. /Fe:test.exe test.cpp`]);
  output = run(path.join(directory, "test.exe"), []);
} else {
  run(process.env.CXX || "c++", ["-O2", "-std=c++17", "-I.", "test.cpp", "-o", "test"]);
  output = run(path.join(directory, "test"), []);
}
assert.deepEqual(output.trim().split(/\s*\r?\n/), [
  "plain 90,60,100@0",
  "two 90,60,100@0 80,60,0@1",
  "running 90,60,100@0 90,64,100@0 90,67,0@0",
  "running-timed 90,60,100@0 90,64,100@5",
  "realtime 90,60,100@0 f8,0,0@1 90,64,100@1 f8,0,0@2 90,67,100@2",
  "program c0,5,0@0 c0,6,0@0 d3,9,0@1",
  "time 90,60,100@656",
  "time-wraps 90,60,100@127 90,61,100@129",
  "sysex 90,60,100@1",
  "sysex-1",
  "sysex-2",
  "sysex-3 fa,0,0@1 90,60,100@3 90,62,100@3",
  "sysex-f7-time 90,60,100@119",
  "sysex-open",
  "after-reset 90,61,100@0",
  "cut-status",
  "cut-second 90,60,100@0",
  "cut-running 90,60,100@0",
  "cut-time 90,60,100@0",
  "only-time",
  "no-status",
  "no-header",
  "half 90,64,100@1",
  "common f2,1,2@0 b0,7,8@0",
  "empty",
  "din 90,60,100 f8,0,0 90,64,100 80,60,0",
  "din-sysex f8,0,0 c1,5,0 c1,6,0",
  "din-common f2,1,2 f1,9,0",
  "din-rest b0,1,2 b0,3,4",
]);
rmSync(directory, { recursive: true, force: true });
console.log("PASS BLE MIDI: running status, real-time, system exclusive over packets and cut packets decode as sent");
