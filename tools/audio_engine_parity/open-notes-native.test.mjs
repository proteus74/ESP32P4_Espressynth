// Runs the list of sounding outgoing notes (open_notes.hpp) natively: every note and bend can be ended where it went.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-open-notes-"));
copyFileSync(path.join(root, "main/features/midi/open_notes.hpp"), path.join(directory, "open_notes.hpp"));
writeFileSync(path.join(directory, "test.cpp"), `#include <cstdio>
#include "open_notes.hpp"
static Feature::Midi::OpenNotes notes;
static void send(uint8_t ports, uint8_t s, uint8_t a, uint8_t b) { printf("%d:%02x,%d,%d ", ports, s, a, b); }
static void show(const char *name) { printf("%s ", name); notes.release(send); printf("\\n"); }
int main() {
  notes.track(1, 0x90, 60, 100); notes.track(6, 0x91, 127, 1); notes.track(2, 0xE3, 0, 80); show("open");
  show("forgotten");
  notes.track(1, 0x90, 60, 100); notes.track(4, 0x90, 60, 90);
  printf("off %d\\n", notes.track(2, 0x80, 60, 0)); show("after-off");
  notes.track(1, 0x9F, 0, 5); notes.track(1, 0x9F, 0, 0); show("velocity-0");
  notes.track(1, 0xE0, 1, 64); notes.track(1, 0xE0, 0, 64); show("centred");
  notes.track(7, 0xB0, 1, 1); show("controller");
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
  "open 1:80,60,0 6:81,127,0 2:e3,0,64", "forgotten", "off 7", "after-off", "velocity-0", "centred", "controller",
]);
rmSync(directory, { recursive: true, force: true });
console.log("PASS open notes: notes and bends end once, on every connection they went to");
