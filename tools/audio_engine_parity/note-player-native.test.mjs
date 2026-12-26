// Runs the touch display's note logic (NotePlayer.h) natively: chords, glissando, pads, hold,
// velocity, pitch bend, modulation and the finger left for the other controls.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-note-player-"));
copyFileSync(path.join(root, "main/features/display/NotePlayer.h"), path.join(directory, "NotePlayer.h"));
writeFileSync(path.join(directory, "test.cpp"), `#include <string>
#include <vector>
#include "NotePlayer.h"
static std::string sent;
static void send(uint8_t status, uint8_t a, uint8_t b) {
  char text[32];
  const char *kind = (status >> 4) == 9 ? "on" : (status >> 4) == 8 ? "off" : (status >> 4) == 11 ? "cc" : "bend";
  snprintf(text, sizeof(text), "%s%d:%d ", kind, status & 15, (status >> 4) == 14 ? a + b * 128 - 8192 : a);
  sent += text;
}
static int failed = 0;
static void expect(const char *what, const std::string &want) {
  if (sent != want) { ++failed; printf("%s: got \\"%s\\", expected \\"%s\\"\\n", what, sent.c_str(), want.c_str()); }
  sent.clear();
}
static void check(const char *what, bool ok) { if (!ok) { ++failed; printf("failed: %s\\n", what); } }
using P = NotePlayer::Point;
static int touch(NotePlayer &player, std::vector<P> points) { return player.touch(points.data(), static_cast<int>(points.size())); }

int main() {
  // Two octaves, white keys 50 wide, black keys up to y = 124 + 100.
  NoteSurface keys; keys.id = 1; keys.x = 100; keys.y = 100; keys.w = 700; keys.h = 200;
  check("white key", keys.keyAt(110, 290) == 0 && keys.keyAt(160, 290) == 2 && keys.keyAt(799, 290) == 23);
  check("black key", keys.keyAt(150, 120) == 1 && keys.keyAt(150, 290) == 2 && keys.keyAt(250, 110) == 5);
  check("outside", keys.keyAt(99, 150) == -1 && keys.keyAt(800, 150) == -1 && keys.keyAt(200, 300) == -1);
  int covered[24] = {};
  for (int x = 100; x < 800; ++x) for (int y = 100; y < 300; ++y) { const int k = keys.keyAt(x, y); check("no gap", k >= 0); if (k >= 0) ++covered[k]; if (failed) return 1; }
  for (int count : covered) check("every key can be hit", count > 1000);
  check("velocity grows downwards", keys.velocity(0, 100) == 30 && keys.velocity(0, 299) == 127 && keys.velocity(1, 224) == 127);

  NotePlayer player(send);
  player.setSurfaces(&keys, 1);
  check("chord belongs to the keyboard", touch(player, {{110, 290}, {210, 290}, {310, 290}}) == -1);
  expect("chord", "on0:48 on0:52 on0:55 ");
  check("lit", player.pressed(keys) == ((1u << 0) | (1u << 4) | (1u << 7)));
  touch(player, {{310, 291}, {111, 290}}); // other order, one finger gone
  expect("finger lifted", "off0:52 ");
  touch(player, {});
  expect("chord ends", "off0:48 off0:55 ");

  touch(player, {{110, 290}}); touch(player, {{140, 290}}); touch(player, {{160, 290}}); touch(player, {{160, 400}}); touch(player, {});
  expect("glissando", "on0:48 off0:48 on0:50 off0:50 ");

  // The finger next to the keyboard works the other controls, until it is lifted.
  check("free finger", touch(player, {{110, 290}, {900, 50}}) == 1);
  check("stays the same", touch(player, {{900, 60}, {111, 290}, {20, 20}}) == 0);
  check("no jump to the next finger", touch(player, {{111, 290}, {20, 20}}) == -1);
  check("dragging onto the keyboard plays nothing", touch(player, {}) == -1);
  sent.clear();
  touch(player, {{900, 250}}); touch(player, {{790, 250}}); touch(player, {});
  expect("dragged onto the keyboard", "");

  // Octave changed while a key is down: the old note still ends.
  touch(player, {{110, 290}});
  keys.first = 60; player.setSurfaces(&keys, 1);
  touch(player, {{112, 290}}); touch(player, {});
  expect("octave change", "on0:48 off0:48 ");
  touch(player, {{110, 290}}); player.setSurfaces(nullptr, 0); touch(player, {});
  expect("area closed", "on0:60 off0:60 ");

  keys.first = 48; keys.holdable = true; player.setSurfaces(&keys, 1);
  player.setHold(true);
  touch(player, {{110, 290}}); touch(player, {}); touch(player, {{210, 290}}); touch(player, {{260, 290}}); touch(player, {});
  expect("hold", "on0:48 on0:52 ");
  check("held keys lit", player.pressed(keys) == ((1u << 0) | (1u << 4)));
  touch(player, {{110, 290}}); touch(player, {});
  expect("touched again", "off0:48 ");
  touch(player, {{310, 290}});
  player.setHold(false);
  expect("hold off", "on0:55 off0:52 off0:55 ");
  touch(player, {});
  expect("nothing left", "");
  player.setHold(true); touch(player, {{110, 290}}); touch(player, {}); sent.clear();
  player.releaseAll();
  expect("another preset", "off0:48 ");
  check("dark", player.pressed(keys) == 0 && player.hold());

  NoteSurface pads; pads.id = 2; pads.kind = NoteSurface::Pads; pads.channel = 9; pads.w = 400; pads.h = 400; pads.velocityByPosition = false;
  for (int i = 0; i < 16; ++i) pads.notes[i] = static_cast<uint8_t>(36 + i);
  check("first pad bottom left", pads.keyAt(10, 390) == 0 && pads.keyAt(390, 10) == 15 && pads.velocity(0, 0) == 100);
  player.setHold(false);
  player.setSurfaces(&pads, 1);
  touch(player, {{10, 390}}); touch(player, {{110, 390}}); touch(player, {});
  expect("pads do not glide", "on9:36 off9:36 ");
  pads.notes[1] = 36; pads.notes[2] = NoteSurface::kNoNote; player.setSurfaces(&pads, 1);
  touch(player, {{10, 390}}); touch(player, {{10, 390}, {110, 390}}); touch(player, {{110, 390}}); touch(player, {{210, 390}}); touch(player, {});
  expect("same note on two pads", "on9:36 off9:36 on9:36 off9:36 ");
  pads.fillScale(62, 0x4A9); // D minor pentatonic
  check("scale", pads.notes[0] == 62 && pads.notes[1] == 65 && pads.notes[2] == 67 && pads.notes[5] == 74);
  pads.fillScale(120, 0x4A9);
  check("scale above 127", pads.notes[3] == 127 && pads.notes[4] == NoteSurface::kNoNote && pads.note(4) == -1);

  NoteSurface strips[2];
  strips[0].id = 3; strips[0].kind = NoteSurface::Bend; strips[0].w = 40; strips[0].h = 201;
  strips[1] = strips[0]; strips[1].id = 4; strips[1].kind = NoteSurface::Mod; strips[1].x = 50;
  player.setSurfaces(strips, 2);
  touch(player, {{10, 100}}); touch(player, {{10, 50}}); touch(player, {{10, 0}}); touch(player, {});
  expect("pitch bend", "bend0:4654 bend0:8191 bend0:0 ");
  touch(player, {{60, 200}}); touch(player, {{60, 100}}); touch(player, {{60, 0}}); touch(player, {});
  expect("modulation stays", "cc0:1 cc0:1 ");
  check("modulation value", player.modulation() == 127 && player.bend() == 0);

  char name[8];
  noteName(60, name, sizeof(name)); check("C4", std::string(name) == "C4");
  noteName(1, name, sizeof(name)); check("C#-1", std::string(name) == "C#-1");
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
  run("cmd.exe", ["/d", "/c", `call "${path.join(installation, "VC/Auxiliary/Build/vcvars64.bat")}" >nul && cl /nologo /EHsc /std:c++17 /I. /Fe:test.exe test.cpp`]);
  run(path.join(directory, "test.exe"), []);
} else {
  run(process.env.CXX || "c++", ["-std=c++17", "-I.", "test.cpp", "-o", "test"]);
  run(path.join(directory, "test"), []);
}
rmSync(directory, { recursive: true, force: true });
console.log("PASS note player: chords, glissando, pads, hold, velocity, pitch bend, modulation, free finger");
