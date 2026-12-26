// Runs the firmware's Quantizer/Random/Chaos/Slew headers natively and data/static/js/modulator-cores.js
// on the same input and compares the outputs sample by sample.
import assert from "node:assert/strict";
import { copyFileSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const engine = path.join(root, "main/audio/engine");
const { MODULATOR_NODES, RandomCore, QuantizerCore, randomLoop } =
  await import(`file://${path.join(root, "data/static/js/modulator-cores.js").replaceAll("\\", "/")}`);
const SAMPLE_RATE = 44100, BLOCK = 128;

// ---- scenarios ----
const signal = (blocks, fn) => Float32Array.from({ length: blocks * BLOCK }, (_, i) => fn(i / SAMPLE_RATE, i));
const constant = (blocks, value) => signal(blocks, () => value);
const pulses = (blocks, period) => signal(blocks, (_, i) => (i % period < period / 4 ? 10 : 0));
const sweep = (blocks) => signal(blocks, (t) => 5 + 4.7 * Math.sin(2 * Math.PI * 0.9 * t) + 0.02 * Math.sin(2 * Math.PI * 170 * t));
const N = 400;
const GLIDE = 0.01; // the firmware draws a glide as straight lines of 32 samples
const scenarios = [
  ...Array.from({ length: 14 }, (_, scaleType) => ({ name: `quantizer scale ${scaleType}`, type: "quantizer",
    params: { scaleType, rootNote: (scaleType * 5) % 12, semitones: scaleType - 7, range: 10 - scaleType / 2, customMask: 0x891 }, inputs: { 0: sweep(N) } })),
  { name: "quantizer trigger + CV", type: "quantizer", params: { scaleType: 2 },
    inputs: { 0: sweep(N), 1: pulses(N, 5000), 2: signal(N, (t) => 10 * t), 3: signal(N, (t) => 8 * t), 4: constant(N, 7.5) } },
  { name: "quantizer resting input", type: "quantizer", params: { scaleType: 5 }, inputs: { 0: signal(N, (_, i) => (i < 20000 ? 4.37 : 6.11)) } },
  { name: "random loop", type: "random", params: { length: 7, seed: 4711, rate: 8, probability: 6, gateLength: 30, min: 2, max: 7 }, inputs: {}, voice: 3 },
  { name: "random glide", type: "random", params: { length: 16, seed: 99, rate: 9, smooth: 6, gateLength: 100, probability: 5 }, inputs: {}, tolerance: GLIDE },
  { name: "random mutating", type: "random", params: { length: 5, seed: 12, rate: 9.5, change: 4 }, inputs: {} },
  { name: "random free", type: "random", params: { rate: 9, smooth: 10, probability: 5 }, inputs: {}, tolerance: GLIDE },
  { name: "random triggered", type: "random", params: { length: 4, seed: 5, smooth: 3, gateLength: 60 }, inputs: { 0: pulses(N, 3000), 1: pulses(N, 17001) }, tolerance: GLIDE },
  { name: "random reset", type: "random", params: { length: 8, seed: 5, rate: 8 }, inputs: { 1: pulses(N, 20000) } },
  { name: "chaos lorenz", type: "chaos", params: { model: 0, rate: 8, chaos: 3 }, inputs: {}, tolerance: 0.05, blocks: 200 },
  { name: "chaos roessler", type: "chaos", params: { model: 1, rate: 9, chaos: 5, gain: 6 }, inputs: {}, tolerance: 0.05 },
  { name: "chaos reset + CV", type: "chaos", params: { model: 0 }, voice: 2, tolerance: 0.05,
    inputs: { 0: pulses(N, 9000), 1: constant(N, 9), 2: constant(N, 6), 3: constant(N, 5) } },
  { name: "slew linear", type: "slew", params: { rise: 3, fall: 2, link: 0 }, inputs: { 0: pulses(N, 9000) } },
  { name: "slew exponential", type: "slew", params: { rise: 4, exponential: 1 }, inputs: { 0: pulses(N, 15000) } },
  { name: "slew CV + off", type: "slew", params: { link: 0, fall: 0 }, inputs: { 0: pulses(N, 9000), 1: constant(N, 2.5) } },
].map((s) => ({ blocks: N, voice: 0, tolerance: 0.004, ...s }));

// ---- native side ----
const directory = mkdtempSync(path.join(os.tmpdir(), "espressynth-modulators-"));
mkdirSync(path.join(directory, "nodes"));
for (const node of ["Quantizer", "Random", "Chaos", "Slew"]) copyFileSync(path.join(engine, `nodes/${node}Node.h`), path.join(directory, `nodes/${node}Node.h`));
const cv = readFileSync(path.join(engine, "CvConventions.h"), "utf8"), cvEnd = cv.indexOf("inline float vcaGain(");
assert.ok(cvEnd > 0);
writeFileSync(path.join(directory, "CvConventions.h"), `${cv.slice(0, cvEnd)}}\n`); // the rest needs the DSP tables
const state = readFileSync(path.join(engine, "NodeState.h"), "utf8").replaceAll("\r\n", "\n");
const states = state.slice(state.indexOf("struct QuantizerState"), state.indexOf("struct MixerState"));
assert.ok(states.includes("struct SlewState"));
const files = {
  "SynthConfig.h": `#pragma once\n#include <cstdint>\n#include <cstddef>\nnamespace synth{constexpr uint32_t kSampleRate=${SAMPLE_RATE};}\n`,
  "DspPrimitives.h": "#pragma once\n#include <cmath>\nnamespace dsp{inline float pow2Lookup(float x){return exp2f(x);}}\n",
  "PresetParser.h": `#pragma once
struct cJSON; struct WidgetParams{
 float quantizerRoot,quantizerScale,quantizerMask,quantizerSemitones,quantizerRange,randomRate,randomSmooth,randomChange,
 randomProbability,randomMin,randomMax,randomGateLength,randomLength,randomSeed,chaosModel,chaosRate,chaosAmount,chaosGain,
 slewRise,slewFall,slewExponential,slewLink; bool sharedByVoices;};
namespace presetparser{inline float getFloat(cJSON*,const char*,float d){return d;} inline bool getBool(cJSON*,const char*,bool d){return d;}}\n`,
  "NodeInstance.h": `#pragma once
#include <cstdint>
#include <cstddef>
#include "SynthConfig.h"
${states}
struct NodeInstance{ uint8_t voiceIndex=0; const float*inPorts[8]={}; float controlValue[8]={}; float*outL=nullptr,*outR=nullptr,*outZ=nullptr;
 QuantizerState quantizer; RandomState randomStore; RandomState *random=&randomStore; ChaosState chaos; SlewState slew; };
inline float*outputPortBuffer(NodeInstance&i,uint8_t p){return p==0?i.outL:p==1?i.outR:i.outZ;}
namespace noderender{
inline bool portIsFed(const NodeInstance&i,int p){return i.inPorts[p]!=nullptr;}
inline float portSample(const NodeInstance&i,int p,size_t n){return i.inPorts[p]?i.inPorts[p][n]:0.0f;}
inline bool audioPortConstantForBlock(const NodeInstance&i,int p,size_t n,float&v){
 if(!i.inPorts[p]){v=0;return true;} v=i.inPorts[p][0]; for(size_t k=1;k<n;++k) if(i.inPorts[p][k]!=v) return false; return true;}
}\n`,
  "test.cpp": `
#include <cstdio>
#include <vector>
#include "nodes/QuantizerNode.h"
#include "nodes/RandomNode.h"
#include "nodes/ChaosNode.h"
#include "nodes/SlewNode.h"
template<class T> static T get(FILE*f){T v{}; if(fread(&v,sizeof v,1,f)!=1) exit(2); return v;}
int main(){
 FILE*in=fopen("in.bin","rb"),*out=fopen("out.bin","wb"); const int count=get<int>(in);
 for(int s=0;s<count;++s){
  const int type=get<int>(in),blocks=get<int>(in),voice=get<int>(in),params=get<int>(in),ports=get<int>(in);
  NodeInstance inst; inst.voiceIndex=(uint8_t)voice; WidgetParams p{};
  if(type==0){nodes::quantizer::parsePreset(nullptr,p);nodes::quantizer::build(inst,p);}
  if(type==1){nodes::random::parsePreset(nullptr,p);nodes::random::build(inst,p,12345u);}
  if(type==2){nodes::chaos::parsePreset(nullptr,p);nodes::chaos::build(inst,p);}
  if(type==3){nodes::slew::parsePreset(nullptr,p);nodes::slew::build(inst,p);}
  for(int k=0;k<params;++k){char name[16]; if(fread(name,16,1,in)!=1) return 2; const float v=get<float>(in);
   const bool ok=type==0?nodes::quantizer::setParam(inst,name,v):type==1?nodes::random::setParam(inst,name,v):type==2?nodes::chaos::setParam(inst,name,v):nodes::slew::setParam(inst,name,v);
   if(!ok){printf("unknown param %s\\n",name);return 3;}}
  if(type==1) inst.random->from=inst.random->target=inst.random->values[0];
  std::vector<float> data[8];
  for(int k=0;k<ports;++k){const int port=get<int>(in); data[port].resize(blocks*${BLOCK}); if(fread(data[port].data(),4,data[port].size(),in)!=data[port].size()) return 2;}
  std::vector<float> o[3]; for(auto&v:o) v.assign(blocks*${BLOCK},0.0f);
  for(int b=0;b<blocks;++b){ const size_t at=b*${BLOCK};
   for(int k=0;k<8;++k) inst.inPorts[k]=data[k].empty()?nullptr:data[k].data()+at;
   inst.outL=o[0].data()+at; inst.outR=o[1].data()+at; inst.outZ=o[2].data()+at;
   if(type==0)nodes::quantizer::render(inst,${BLOCK}); if(type==1)nodes::random::render(inst,${BLOCK});
   if(type==2)nodes::chaos::render(inst,${BLOCK}); if(type==3)nodes::slew::render(inst,${BLOCK}); }
  for(auto&v:o) fwrite(v.data(),4,v.size(),out);
 }
 fclose(out); return 0;}
`,
};
for (const [name, text] of Object.entries(files)) writeFileSync(path.join(directory, name), text);
const TYPES = ["quantizer", "random", "chaos", "slew"];
const int = (v) => Buffer.from(Int32Array.of(v).buffer), float = (v) => Buffer.from(Float32Array.of(v).buffer);
const chunks = [int(scenarios.length)];
for (const s of scenarios) {
  const params = Object.entries(s.params), inputs = Object.entries(s.inputs);
  chunks.push(int(TYPES.indexOf(s.type)), int(s.blocks), int(s.voice), int(params.length), int(inputs.length));
  for (const [name, value] of params) { const b = Buffer.alloc(16); b.write(name); chunks.push(b, float(value)); }
  for (const [port, data] of inputs) chunks.push(int(Number(port)), Buffer.from(data.buffer, 0, s.blocks * BLOCK * 4));
}
writeFileSync(path.join(directory, "in.bin"), Buffer.concat(chunks));
function run(command, args) {
  const result = spawnSync(command, args, { cwd: directory, encoding: "utf8", windowsVerbatimArguments: command === "cmd.exe", timeout: 60000 });
  if (result.error) throw result.error;
  assert.equal(result.status, 0, result.stdout + result.stderr);
  return result.stdout;
}
if (process.platform === "win32") {
  const vswhere = path.join(process.env["ProgramFiles(x86)"], "Microsoft Visual Studio/Installer/vswhere.exe");
  const installation = run(vswhere, ["-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"]).trim();
  run("cmd.exe", ["/d", "/c", `call "${path.join(installation, "VC/Auxiliary/Build/vcvars64.bat")}" >nul && cl /nologo /O2 /EHsc /std:c++17 /I. /Fe:test.exe test.cpp`]);
  run(path.join(directory, "test.exe"), []);
} else {
  run(process.env.CXX || "c++", ["-std=c++17", "-O2", "-I.", "test.cpp", "-o", "test"]);
  run(path.join(directory, "test"), []);
}
const bytes = readFileSync(path.join(directory, "out.bin"));
const native = new Float32Array(bytes.buffer, bytes.byteOffset, bytes.length / 4);

// ---- comparison ----
let at = 0, failed = 0;
for (const s of scenarios) {
  const { ports, outputs, create } = MODULATOR_NODES[s.type];
  const core = s.type === "random" ? new RandomCore(s.params, s.voice, 12345) : create(s.params, s.voice);
  const length = s.blocks * BLOCK, js = [0, 1, 2].map(() => new Float32Array(length));
  for (let b = 0; b < s.blocks; b += 1) {
    const cut = (data) => data.subarray(b * BLOCK, (b + 1) * BLOCK);
    core.render(ports.map((_, p) => (s.inputs[p] ? cut(s.inputs[p]) : null)), js.map(cut), BLOCK, SAMPLE_RATE);
  }
  const report = outputs.map((name, o) => {
    let different = 0, worst = 0;
    for (let i = 0; i < length; i += 1) {
      const d = Math.abs(native[at + o * length + i] - js[o][i]);
      if (!(d <= s.tolerance)) different += 1;
      worst = Math.max(worst, d);
    }
    // A step may land one sample earlier or later (float against double).
    return { name, different, worst, ok: different <= length * 0.002, moves: new Set(js[o]).size > 1 };
  });
  at += 3 * length;
  const ok = report.every((r) => r.ok && r.moves) || (s.name === "quantizer resting input" && report.every((r) => r.ok));
  if (!ok) failed += 1;
  console.log(`${ok ? "PASS" : "FAIL"}  ${s.name}  - ${report.map((r) => `${r.name}: ${r.different} off, worst ${r.worst.toFixed(4)}`).join("; ")}`);
}

// ---- behaviour ----
const loopRun = (params, voice) => {
  const core = new RandomCore({ rate: 10, ...params }, voice, 1), value = new Float32Array(BLOCK), gate = new Float32Array(BLOCK), seen = [];
  for (let b = 0; b < 200; b += 1) { core.render([], [value, gate], BLOCK, SAMPLE_RATE); seen.push(core.target); }
  return seen.filter((v, i) => v !== seen[i - 1]);
};
const loop = loopRun({ length: 4, seed: 8 }, 0);
assert.ok(loop.length > 12);
loop.forEach((v, i) => assert.equal(v, loop[i % 4], "Change 0 % repeats the loop"));
assert.deepEqual(loop.slice(0, 4), randomLoop(8, 0).slice(0, 4).map((s) => s.value));
assert.notDeepEqual(loop.slice(0, 4), loopRun({ length: 4, seed: 8 }, 1).slice(0, 4), "each voice has its own loop");
const semitone = (core, note) => { const out = new Float32Array(1), t = new Float32Array(1); core.render([Float32Array.of(5 + (note - 60) / 12)], [out, t], 1, SAMPLE_RATE); return Math.round((out[0] - 5) * 12 + 60); };
const major = new QuantizerCore({ scaleType: 1, rootNote: 2 });
assert.deepEqual([62, 64, 66, 67, 69, 71, 73].map((n) => semitone(major, n)), [62, 64, 66, 67, 69, 71, 73], "D major stays");
assert.equal(semitone(major, 65.2), 66, "between E and F# the nearest wins");
console.log("PASS  loop repeats, voices differ, scale notes stay");
if (failed) { console.error(`${failed} failed`); process.exit(1); }
