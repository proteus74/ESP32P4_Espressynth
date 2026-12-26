// Faces and wiring of the Quantizer, Random, Chaos and Slew nodes, and the "Random Garden" preset. Needs no device.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined, args: ["--autoplay-policy=no-user-gesture-required"] });
const page = await browser.newPage({ viewport: { width: 1700, height: 1300 } });
const errors = [];
page.on("pageerror", (error) => errors.push(error.message));
await page.addInitScript(() => {
  window.__sent = [];
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    readyState = 1;
    send(text) { try { window.__sent.push(JSON.parse(text)); } catch { /* not JSON */ } }
    close() {}
  };
});
const widget = (id, type, x, y, params = {}) => ({ id, type, label: type, ui: { x, y, pageId: "generator" }, params });
const cable = (id, from, fromPort, to, toPort) => ({ id, from: { widgetId: from, portId: fromPort }, to: { widgetId: to, portId: toPort } });
const nodes = {
  schemaVersion: 4,
  uiPages: [{ id: "generator", title: "Source" }],
  pages: {
    generator: {
      widgets: [
        widget("q", "quantizer", 0, 0, { rootNote: 2, scaleType: 2, semitones: 3, range: 5 }),
        widget("r", "random", 420, 0, { length: 6, seed: 77, rate: 8, global: false }),
        widget("c", "chaos", 840, 0, { model: 1, chaos: 5 }),
        widget("s", "slew", 1180, 0, { rise: 3, fall: 5, link: 0 }),
        widget("m", "midi-in", 0, 560, { voices: 4 }),
        widget("o", "fm-oscillator", 420, 620, {}),
        widget("k", "const", 1180, 500, { value: 7.5 }),
      ],
      connections: [cable("1", "r", "out", "q", "in"), cable("2", "q", "out", "o", "pitchCv"), cable("3", "k", "value", "c", "rate"), cable("4", "k", "value", "q", "transpose")],
    },
    fx: { widgets: [], connections: [] },
  },
};
const garden = JSON.parse(readFileSync(path.join(root, "littlefs_data/presets/Random Garden.json"), "utf8"));
await page.route("http://nodes.test/**", async (route) => {
  const url = new URL(route.request().url());
  if (url.pathname === "/api/preset" && route.request().method() === "GET") {
    const name = url.searchParams.get("name") || "Nodes";
    return route.fulfill({ contentType: "application/json", headers: { "X-Preset-Name": name }, body: JSON.stringify(name === "Garden" ? garden : nodes) });
  }
  if (url.pathname === "/api/presets") return route.fulfill({ contentType: "application/json", body: JSON.stringify({ presets: ["Nodes", "Garden"] }) });
  if (url.pathname.startsWith("/api/")) return route.fulfill({ contentType: "application/json", body: "{}" });
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") {
      body = Buffer.concat([body, Buffer.from(`
window.__t = { serializePreset, engine: audioEngine, applyPresetData, deliverToWidget, undoLastAction, createWidget, setConnected: (a, b, c, d) => createConnection(a, b, c, d),
  removePort: (id, port) => removeConnectionsForPort(id, port, "in"), connections: () => connections };
`)]);
    }
    return route.fulfill({ contentType: { ".js": "text/javascript", ".css": "text/css" }[path.extname(file)] || "text/html", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});
const check = (name) => console.log(`PASS  ${name}`);
const params = (id) => page.evaluate((w) => window.__t.serializePreset().pages.generator.widgets.find((x) => x.id === w).params, id);
const voices = (id) => page.evaluate((w) => window.__t.engine.getVoiceCount(w), id);

await page.goto("http://nodes.test/");
await page.waitForFunction(() => window.__t && document.getElementById("s") && window.__t.connections().length === 4);
assert.deepEqual(await params("q"), { rootNote: 2, scaleType: 2, customMask: 2741, semitones: 3, range: 5 });
assert.deepEqual(await params("r"), { rate: 8, smooth: 0, change: 0, probability: 10, min: 0, max: 10, gateLength: 50, length: 6, seed: 77, global: false });
assert.deepEqual(await params("s"), { rise: 3, fall: 5, exponential: 0, link: 0 });
check("parameters survive loading and saving");
assert.equal((await params("c")).rate, 7.5);
check("a control cable moves the slider of its port");

await page.locator("#q .quantizer-keys").waitFor();
const on = () => page.$$eval("#q .quantizer-keys button.on", (keys) => keys.map((k) => k.title));
assert.deepEqual(await on(), ["C", "D", "E", "F", "G", "A", "A#"], "D minor");
await page.evaluate(() => document.querySelector('#q [data-note="4"]').click());
assert.deepEqual(await on(), ["C", "D", "F", "G", "A", "A#"]);
let q = await params("q");
assert.equal(q.scaleType, 13);
assert.equal(q.customMask, 0x5AD & ~(1 << 2));
await page.evaluate(() => window.__t.undoLastAction());
await page.waitForFunction(() => document.querySelector("#q .quantizer-keys .on[data-note='4']"));
assert.equal((await params("q")).scaleType, 2);
check("keys edit the scale, undo brings it back");

await page.evaluate(() => { document.querySelector("#r .modulator-dice").click(); });
const seed = (await params("r")).seed;
assert.notEqual(seed, 77);
await page.waitForFunction((s) => window.__sent.some((m) => m.widgetId === "r" && m.params.seed === s), seed);
await page.evaluate(() => window.__t.undoLastAction());
await page.waitForFunction(() => document.querySelector('#r [data-param="seed"]')?.value === "77");
check("the dice makes a new loop, undo brings it back");

assert.equal(await page.$eval('#s [data-param="fall"]', (x) => x.disabled), false);
await page.evaluate(() => document.querySelector('#s [data-toggle="link"]').click());
assert.equal((await params("s")).link, 1);
assert.equal(await page.$eval('#s [data-param="fall"]', (x) => x.disabled && x.value), "3");
check("Link ties Fall to Rise");

// midi-in reaches the oscillator only now; Random leads into that per-voice path.
assert.equal(await voices("r"), 1);
await page.evaluate(() => window.__t.setConnected("m", "gate", "o", "gate"));
assert.deepEqual([await voices("o"), await voices("r"), await voices("q"), await voices("c")], [4, 4, 4, 1]);
await page.evaluate(() => document.querySelector('#r [data-toggle="global"]').click());
assert.deepEqual([await voices("o"), await voices("r"), await voices("q")], [4, 1, 1]);
assert.equal((await params("r")).global, true);
await page.evaluate(() => document.querySelector('#r [data-toggle="global"]').click());
assert.equal(await voices("r"), 4);
check("one movement per voice, or one for all with Global");

const run = (fn, arg) => page.evaluate(async ([source, a]) => {
  const e = window.__t.engine;
  await e.ensureContext().resume();
  await new Promise((r) => setTimeout(r, 900));
  return new Function("e", "a", `return (${source})(e, a)`)(e, a);
}, [fn.toString(), arg]);
const state = await run((e) => {
  const cores = e.getModulatorCores("q");
  return { running: e.isRunning(), notes: cores.map((c) => c.sounding), r: e.getModulatorCores("r").map((c) => c.loop[0].value), transposed: e.nodes.get("q").instances[0].held[4]?.[0] };
});
assert.ok(state.running);
assert.equal(new Set(state.r).size, 4, "voices differ");
assert.equal(state.transposed, 7.5);
// D minor, transposed by the cable: (7.5 - 5) * 4.8 = 12 semitones.
state.notes.forEach((n) => assert.ok([2, 4, 5, 7, 9, 10, 0].includes(n % 12), `note ${n}`));
check("browser sound: quantized notes, cable overrides the setting");
if (process.env.SHOT) await page.screenshot({ path: process.env.SHOT });
await page.evaluate(() => window.__t.removePort("q", "transpose"));
assert.equal(await run((e) => e.nodes.get("q").instances[0].held[4]), null);
check("without the cable the node's own setting is back");

await page.evaluate((data) => window.__t.applyPresetData(data), garden);
await page.waitForFunction(() => document.getElementById("melody") && !document.getElementById("q"));
const levels = await page.evaluate(async () => {
  const e = window.__t.engine, notes = new Set(), chaos = new Set();
  let gate = 0;
  for (let i = 0; i < 120; i += 1) {
    await new Promise((r) => setTimeout(r, 30));
    notes.add(e.getModulatorCores("quantizer")[0].sounding);
    chaos.add(e.getModulatorCores("chaos")[0].last[0]);
    if (e.getModulatorCores("melody")[0].gateOn) gate += 1;
  }
  return { notes: [...notes], chaos: chaos.size, gate };
});
assert.ok(levels.notes.length >= 3, JSON.stringify(levels));
levels.notes.forEach((n) => assert.ok([9, 0, 2, 4, 7].includes(n % 12), `A minor pentatonic: ${n}`));
assert.ok(levels.chaos > 20 && levels.gate > 0 && levels.gate < 120);
if (process.env.SHOT) await page.screenshot({ path: process.env.SHOT.replace(".png", "-garden.png") });
check("Random Garden plays by itself");
assert.deepEqual(errors, []);
await browser.close();
