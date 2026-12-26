// Runs the list of what MIDI inputs hold in the synth (input_notes.hpp) natively: a source that goes away ends its
// notes, pedal and bend, and nothing that another source still holds.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-input-notes-"));
copyFileSync(path.join(root, "main/features/midi/input_notes.hpp"), path.join(directory, "input_notes.hpp"));
writeFileSync(path.join(directory, "test.cpp"), `#include <cstdio>
#include "input_notes.hpp"
static Feature::Midi::InputNotes notes;
static void gone(const char *name, unsigned sources, int limit = 100) {
  printf("%s", name);
  const int count = notes.release(static_cast<uint16_t>(sources), limit,
                                  [](uint8_t source, uint8_t s, uint8_t a, uint8_t b) { printf(" %d:%02x,%d,%d", source, s, a, b); });
  printf(" =%d\\n", count);
}
int main() {
  notes.track(0, 0x90, 60, 100); notes.track(0, 0x91, 127, 1); notes.track(4, 0x90, 62, 90);
  gone("usb-0", 1 << 0);
  gone("again", 1 << 0);
  gone("ble-0", 1 << 4);
  notes.track(0, 0x90, 60, 100); notes.track(0, 0x80, 60, 0); notes.track(1, 0x9F, 5, 9); notes.track(1, 0x9F, 5, 0);
  gone("released", 0xFFFF);
  notes.track(0, 0x90, 60, 100); notes.track(4, 0x90, 60, 80);
  gone("shared-first", 1 << 0);
  gone("shared-last", 1 << 4);
  notes.track(2, 0x90, 60, 100); notes.track(5, 0x90, 60, 80); notes.track(5, 0x90, 61, 80);
  gone("both", 1 << 2 | 1 << 5);
  notes.track(3, 0xB2, 64, 127); notes.track(3, 0xE2, 0, 80); notes.track(3, 0xB2, 1, 99); notes.track(8, 0xB2, 64, 64);
  gone("pedal-shared", 1 << 3);
  gone("pedal", 1 << 8);
  notes.track(3, 0xB0, 64, 127); notes.track(3, 0xB0, 64, 0); notes.track(3, 0xE0, 1, 1); notes.track(3, 0xE0, 0, 64);
  gone("pedal-up", 1 << 3);
  notes.track(1, 0x90, 60, 1); notes.track(2, 0x90, 61, 1); notes.track(1, 0x93, 62, 1); notes.track(1, 0xB0, 123, 0);
  gone("all-notes-off", 0xFFFF);
  for (int note = 0; note < 5; ++note) notes.track(9, 0x90, static_cast<uint8_t>(note), 1);
  gone("limit", 1 << 9, 2);
  gone("rest", 1 << 9, 2);
  gone("rest", 1 << 9, 2);
  notes.track(16, 0x90, 1, 1); notes.track(200, 0x90, 1, 1);
  gone("no-source", 0xFFFF);
  // A note-off, a pedal release and a bend back to the centre that the synth did not take are sent again.
  notes.track(1, 0x90, 60, 100); notes.track(1, 0xB0, 64, 127); notes.track(1, 0xE0, 0, 70); notes.track(1, 0x90, 61, 100);
  printf("lost %d%d%d%d%d\\n", notes.lost(1, 0x80, 60, 0), notes.lost(1, 0xB0, 64, 0), notes.lost(1, 0xE0, 0, 64),
         notes.lost(1, 0x90, 62, 100), notes.lost(1, 0xB0, 7, 0));
  gone("lost-again", 1 << 15);
  gone("lost-device", 1 << 1);
  // The same for a release that got lost while a device was going away.
  notes.track(2, 0x93, 40, 1);
  gone("gone", 1 << 2);
  notes.lost(2, 0x83, 40, 0); notes.lost(16, 0x83, 41, 0);
  gone("gone-device", 1 << 2);
  gone("gone-again", 1 << 15);
  notes.lost(15, 0x90, 40, 0); notes.track(15, 0x80, 40, 0);
  gone("arrived", 1 << 15);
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
  "usb-0 0:80,60,0 0:81,127,0 =2",
  "again =0",
  "ble-0 4:80,62,0 =1",
  "released =0",
  "shared-first =0",
  "shared-last 4:80,60,0 =1",
  "both 2:80,60,0 5:80,61,0 =2",
  "pedal-shared 3:e2,0,64 =1",
  "pedal 8:b2,64,0 =1",
  "pedal-up =0",
  "all-notes-off 1:83,62,0 =1",
  "limit 9:80,0,0 9:80,1,0 =2",
  "rest 9:80,2,0 9:80,3,0 =2",
  "rest 9:80,4,0 =1",
  "no-source =0",
  "lost 11100",
  "lost-again 15:80,60,0 15:b0,64,0 15:e0,0,64 =3",
  "lost-device 1:80,61,0 =1",
  "gone 2:83,40,0 =1",
  "gone-device =0",
  "gone-again 15:83,40,0 =1",
  "arrived =0",
]);
rmSync(directory, { recursive: true, force: true });
console.log("PASS input notes: a source that goes away ends what it held, and only that");
