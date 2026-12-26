// Runs the sending side of the USB MIDI host (usb_midi_host.hpp) natively: one queue for several devices, the
// index of the device in the upper half of the cable byte. A full device waits, an unplugged one is skipped.
import assert from "node:assert/strict";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const usb = readFileSync(path.join(root, "main/features/usb/host/usb_midi_host.hpp"), "utf8");
function method(source, signature) {
  const start = source.indexOf(signature);
  if (start < 0) throw new Error(signature);
  let end = source.indexOf("{", start), depth = 1;
  while (depth && ++end < source.length) {
    if (source[end] === "{") ++depth;
    if (source[end] === "}") --depth;
  }
  return source.slice(start, end + 1);
}
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-usb-midi-"));
writeFileSync(path.join(directory, "test.cpp"), `#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <vector>
struct tx_message_t { uint8_t cable, length, data[3]; };
std::deque<tx_message_t> transmit;
auto *tx_queue = &transmit;
bool connected = true;
uint8_t tx_offset = 0;
std::atomic<bool> tx_drain_pending{false};
constexpr int pdTRUE = 1;
int xQueuePeek(std::deque<tx_message_t> *q, tx_message_t *p, int) { if (q->empty()) return 0; *p = q->front(); return 1; }
int xQueueReceive(std::deque<tx_message_t> *q, tx_message_t *p, int) { if (q->empty()) return 0; *p = q->front(); q->pop_front(); return 1; }
void xQueueReset(std::deque<tx_message_t> *q) { q->clear(); }
bool mounted[4] = {true, true, false, true};
size_t capacity[4] = {};
bool tuh_midi_mounted(uint8_t idx) { return mounted[idx]; }
uint32_t tuh_midi_stream_write(uint8_t idx, uint8_t cable, const uint8_t *data, uint32_t count) {
  const uint32_t n = static_cast<uint32_t>(capacity[idx] < count ? capacity[idx] : count);
  for (uint32_t i = 0; i < n; ++i) printf(" %d.%d:%02x", idx, cable, data[i]);
  capacity[idx] -= n;
  return n;
}
void tuh_midi_write_flush(uint8_t idx) { printf(" flush%d", idx); }
${method(usb, "inline void tx_drain(")}
static void drain(const char *name) {
  printf("%s", name);
  tx_drain(nullptr);
  printf(" | waiting=%d offset=%d\\n", static_cast<int>(transmit.size()), tx_offset);
}
int main() {
  transmit.push_back({0x00, 3, {0x90, 60, 100}});
  transmit.push_back({0x10, 3, {0x90, 60, 100}});
  transmit.push_back({0x23, 2, {0xC0, 5, 0}});   // device 2 was unplugged while this waited
  transmit.push_back({0x31, 1, {0xF8, 0, 0}});
  capacity[0] = capacity[3] = 64;
  capacity[1] = 2;
  drain("first-full");
  drain("still-full");
  capacity[1] = 64;
  drain("space");
  drain("empty");
  transmit.push_back({0x10, 3, {0x80, 60, 0}});
  connected = false;
  drain("nothing-connected");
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
  run("cmd.exe", ["/d", "/c", `call "${path.join(installation, "VC/Auxiliary/Build/vcvars64.bat")}" >nul && cl /nologo /O2 /EHsc /std:c++17 /Fe:test.exe test.cpp`]);
  output = run(path.join(directory, "test.exe"), []);
} else {
  run(process.env.CXX || "c++", ["-O2", "-std=c++17", "test.cpp", "-o", "test"]);
  output = run(path.join(directory, "test"), []);
}
assert.deepEqual(output.trim().split(/\s*\r?\n/), [
  "first-full 0.0:90 0.0:3c 0.0:64 1.0:90 1.0:3c flush0 flush1 | waiting=3 offset=2",
  "still-full flush1 | waiting=3 offset=2",
  "space 1.0:64 3.1:f8 flush1 flush3 | waiting=0 offset=0",
  "empty | waiting=0 offset=0",
  "nothing-connected | waiting=0 offset=0",
]);
rmSync(directory, { recursive: true, force: true });
console.log("PASS USB MIDI to several devices: a full one waits, an unplugged one is skipped, every one is flushed");
