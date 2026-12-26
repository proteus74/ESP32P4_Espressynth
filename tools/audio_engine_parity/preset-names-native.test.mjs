// Runs the firmware's preset name list (sorting, taken names, next free name, forbidden names)
// natively on a made-up directory.
import assert from "node:assert/strict";
import { copyFileSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const synth = path.join(root, "main/features/synth");
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-preset-names-"));
for (const file of ["PresetNames.hpp", "PresetPaths.h"]) copyFileSync(path.join(synth, file), path.join(directory, file));
const source = readFileSync(path.join(synth, "PresetPaths.cpp"), "utf8").replaceAll("\r\n", "\n");
const start = source.indexOf("bool isSafeName(");
assert.ok(start > 0);
const isSafeName = source.slice(start, source.indexOf("\n}\n", start) + 3);

const files = {
  "esp_heap_caps.h": `#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
inline void *heap_caps_realloc(void *p, size_t n, int) { return realloc(p, n); }
inline void heap_caps_free(void *p) { free(p); }
`,
  "strings.h": `#pragma once
#include <cstring>
#ifdef _MSC_VER
#define strcasecmp _stricmp
#else
#include_next <strings.h>
#endif
`,
  "dirent.h": `#pragma once
#include <string>
#include <vector>
struct dirent { char d_name[256]; };
struct DIR { size_t next; dirent entry; };
inline std::vector<std::string> gFiles;
inline DIR *opendir(const char *) { return new DIR{}; }
inline dirent *readdir(DIR *dir) {
  if (dir->next == gFiles.size()) return nullptr;
  snprintf(dir->entry.d_name, sizeof(dir->entry.d_name), "%s", gFiles[dir->next++].c_str());
  return &dir->entry;
}
inline int closedir(DIR *dir) { delete dir; return 0; }
`,
  "test.cpp": `#include <cstdio>
#include "PresetNames.hpp"
namespace presetpaths {
${isSafeName}}
static int failed = 0;
static void same(const std::string &got, const std::string &want) {
  if (got != want) { ++failed; printf("got \\"%s\\", expected \\"%s\\"\\n", got.c_str(), want.c_str()); }
}
static void check(bool ok, const char *what) { if (!ok) { ++failed; printf("failed: %s\\n", what); } }
static std::string freeName(const std::string &name) {
  char out[presetpaths::kMaxNameLen] = "";
  presetnames::List().freeName(name.c_str(), out, sizeof(out));
  return out;
}
int main() {
  gFiles = {"moog.json.live", "beta.json", "Alpha.json", "current.json", "alpha 2.json", ".last", ".json", "Zed.json",
            "notes.txt", "Moog.json", "Moog 2.json", "99.json"};
  {
    presetnames::List list;
    std::string all;
    for (size_t i = 0; i < list.count(); ++i) all += std::string(list[i]) + "|";
    same(all, "99|Alpha|alpha 2|beta|Moog|Moog 2|Zed|");
    check(list.indexOf("beta") == 3 && list.indexOf("Beta") == -1, "indexOf is exact");
    same(list.taken("MOOG") ? list.taken("MOOG") : "", "Moog");
    check(list.taken("Moog 3") == nullptr, "free name");
  }
  same(freeName("Moog"), "Moog 3");
  same(freeName("Moog 2"), "Moog 3");
  same(freeName("Alpha"), "Alpha 3"); // "alpha 2" counts as taken
  same(freeName("beta"), "beta 2");
  same(freeName("DX7"), "DX7 2");
  same(freeName("99"), "99 2");
  same(freeName(""), "New Preset");
  gFiles.push_back("New Preset.json");
  same(freeName(""), "New Preset 2");
  const std::string longest = freeName(std::string(57, 'x') + "\\xC3\\xA4" + "yyyy");
  same(longest, std::string(57, 'x') + " 2"); // no half umlaut
  check(presetnames::isAllowed(longest.c_str()), "a generated name is allowed");

  for (const char *name : {"Moog", "a.b", "P\\xC3\\xA4" "d", "a b"}) check(presetnames::isAllowed(name), name);
  for (const char *name : {"", "a/b", "a\\\\b", ".a", "a..b", "Current", "a\\"b"}) check(!presetnames::isAllowed(name), name);

  gFiles.clear();
  check(presetnames::List().count() == 0, "empty directory");
  for (int i = 0; i < 300; ++i) gFiles.push_back("P " + std::to_string(999 - i) + ".json");
  presetnames::List many;
  check(many.count() == 300, "more than 256 names");
  same(many[0], "P 700");
  same(many[299], "P 999");

  const uint32_t names = presetnames::gNamesSequence, content = presetnames::gContentSequence;
  presetnames::contentChanged("a");
  check(presetnames::gNamesSequence == names && presetnames::gContentSequence == content + 1, "contentChanged");
  presetnames::namesChanged("b");
  check(presetnames::gNamesSequence == names + 1 && presetnames::gContentSequence == content + 2, "namesChanged");
  presetnames::contentChanged("a");
  presetnames::namesChanged(nullptr);
  presetnames::Changes changes = presetnames::takeChanges();
  check(changes.count == 2 && changes.contains("a") && changes.contains("b") && !changes.contains("c"), "changed files");
  check(!presetnames::takeChanges().contains("a"), "changes are taken once");
  for (int i = 0; i < 20; ++i) presetnames::contentChanged(std::to_string(i).c_str());
  check(presetnames::takeChanges().contains("c"), "too many changes: read everything");
  check(!presetnames::takeChanges().contains("c"), "and only once");
  presetnames::everythingChanged();
  check(presetnames::takeChanges().contains("c"), "everythingChanged");
  return failed;
}
`,
};
for (const [name, text] of Object.entries(files)) writeFileSync(path.join(directory, name), text);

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
console.log("PASS preset names: order, taken names, next free name, forbidden names, more than 256 presets");
