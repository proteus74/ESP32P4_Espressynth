// Runs small parts of the firmware natively: soft takeover, Program Change numbers, the network name and the first
// segment of the DX envelope.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-device-basics-"));
for (const file of ["main/audio/engine/SoftTakeover.h", "main/features/synth/ProgramNumbers.h", "main/features/net/hostname.h"])
  copyFileSync(path.join(root, file), path.join(directory, path.basename(file)));
// The scheduler alone: the node around it needs the whole engine.
const node = readFileSync(path.join(root, "main/audio/engine/nodes/DxEnvelopeNode.h"), "utf8").replaceAll("\r\n", "\n");
const start = node.indexOf("inline float clampLevel(");
const end = node.indexOf("struct DxEnvelopeState");
assert.ok(start > 0 && end > start);
writeFileSync(path.join(directory, "scheduler.h"), `#include <cstdint>
#include <cstddef>
namespace cv { constexpr float kMaxVolts = 10.0f; }
struct EnvelopePosition { uint8_t segment; float progress; };
inline uint32_t g_envelopeGateCount = 0;
${node.slice(start, end)}`);
writeFileSync(path.join(directory, "test.cpp"), String.raw`
#include <cstdio>
#include <cstring>
#include "SoftTakeover.h"
#include "ProgramNumbers.h"
#include "hostname.h"
#include "scheduler.h"
static int failed = 0;
static void check(const char *what, bool ok) { if (!ok) { ++failed; printf("failed: %s\n", what); } }
static void host(const char *name, const char *expected) {
  char out[32]; Feature::Net::make_hostname(name, out, sizeof(out));
  if (strcmp(out, expected) != 0) { ++failed; printf("failed: \"%s\" -> \"%s\", not \"%s\"\n", name, out, expected); }
}
int main() {
  { // The controller stands at 20, the value at 80.
    synth::SoftTakeover t;
    check("far away", !t.feed(7, 20, 80, 0) && t.direction(0) == 1);
    check("still below", !t.feed(7, 60, 80, 10));
    check("crossing", t.feed(7, 95, 80, 20) && t.direction(20) == 0);
    check("follows, also in leaps", t.feed(7, 10, 95, 30) && t.feed(7, 120, 10, 40));
    check("changed elsewhere", !t.feed(7, 119, 50, 50) && t.direction(50) == -1);
    check("close enough", t.feed(7, 53, 50, 60));
    check("another controller", !t.feed(8, 100, 53, 70));
    check("hint ends", t.direction(70 + synth::SoftTakeover::kShownMs) == 0);
    t.feed(8, 53, 53, 80); t.reset();
    check("after a reset", !t.feed(8, 100, 53, 90));
    check("no crossing out of the unknown", !t.feed(9, 10, 53, 100) && !t.feed(9, 12, 53, 100));
  }
  {
    ProgramNumbers n;
    check("assign", n.assign("Moog", 5) && n.numberOf("Moog") == 5 && !strcmp(n.name(5), "Moog") && !n.assign("Moog", 5));
    check("move", n.assign("Moog", 128) && n.name(5)[0] == 0 && n.numberOf("Moog") == 128);
    check("take over", n.assign("FM8", 128) && n.numberOf("Moog") == 0);
    check("rename", n.renamed("FM8", "FM 9") && n.numberOf("FM 9") == 128 && n.numberOf("FM8") == 0 && !n.renamed("x", "y"));
    check("limits", !n.assign("A", 129) && !n.assign("A", -1) && !n.assign("", 1) && n.name(0)[0] == 0 && n.name(129)[0] == 0);
    check("free", n.assign("FM 9", 0) && n.numberOf("FM 9") == 0 && !n.assign("FM 9", 0) && n.numberOf("") == 0);
  }
  host("Studio Synth", "studio-synth"); host("", "espressynth"); host(" -- ", "espressynth");
  host("B\xC3\xBChne (links)!", "buehne-links"); host("Gr\xC3\x96\xC3\x9F" "e", "groesse"); host("\xE6\x97\xA5 1", "1");
  host("abcdefghijklmnopqrstuvwxyz0123456789", "abcdefghijklmnopqrstuvwxyz01234");
  { // A note's pitch arrives after its gate: the first segment has to run at the new speed.
    const float levels[4] = {10, 8, 7, 0}, slow[4] = {1, 1, 1, 1}, fast[4] = {0.1f, 0.1f, 0.1f, 0.1f};
    const auto samples = [](nodes_scheduler &s) { int n = 0; while (s.current() < 10.0f && n < 100000) { s.process(); ++n; } return n; };
    nodes_scheduler s; s.configure(levels, slow, 1000);
    s.gateOn(); s.configure(levels, fast, 1000); s.settle();
    check("first segment with the new time", samples(s) == 100);
    nodes_scheduler r; r.configure(levels, slow, 1000); r.gateOn(); r.settle();
    r.process(); r.configure(levels, fast, 1000);
    check("a running segment keeps its time", samples(r) == 999);
  }
  return failed;
}
`.replaceAll("nodes_scheduler", "DxEnvelopeScheduler"));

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
console.log("PASS device basics: takeover, program numbers, network name, first envelope segment");
