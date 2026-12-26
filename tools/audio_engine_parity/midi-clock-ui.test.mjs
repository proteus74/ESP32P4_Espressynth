// Play/Stop, the locked tempo with an external clock, Settings > MIDI & Clock and the MIDI-Out node. Needs no device.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const page = await browser.newPage({ viewport: { width: 1700, height: 1300 } });
const errors = [];
page.on("pageerror", (error) => errors.push(error.message));
page.on("dialog", (dialog) => dialog.accept());
await page.addInitScript(() => {
  window.__sent = [];
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    readyState = 1;
    constructor() { super(); window.__ws = this; }
    send(text) { try { window.__sent.push(JSON.parse(text)); } catch { /* not JSON */ } }
    close() {}
  };
});
const ui = { x: 0, y: 0, pageId: "generator" };
const preset = {
  schemaVersion: 4, masterClock: { bpm: 100 }, uiTabOrder: ["generator", "fx"],
  pages: {
    generator: {
      widgets: [
        { id: "o", type: "midi-out", ui, params: { channel: 5, target: 3, cc1: 7, cc2: 11 } },
        { id: "c", type: "clock", ui: { ...ui, x: 420 }, params: { pulseMs: 100 } },
        { id: "v", type: "voltmeter", ui: { ...ui, x: 820 }, params: {} },
      ],
      connections: [{ id: "1", from: { widgetId: "c", portId: "run" }, to: { widgetId: "o", portId: "gate" } }],
    },
    fx: { widgets: [], connections: [] },
  },
};
const midi = { computerPort: false, externalClock: false, sendClock: false, sendPlayed: false, thru: false, ccFeedback: false, hasComputerPort: true, computerPortActive: false };
const posts = [];
await page.route("http://midi.test/**", async (route) => {
  const url = new URL(route.request().url());
  const json = (body) => route.fulfill({ contentType: "application/json", headers: { "X-Preset-Name": "Midi" }, body: JSON.stringify(body) });
  if (url.pathname === "/api/preset" && route.request().method() === "GET") return json(preset);
  if (url.pathname === "/api/presets") return json({ presets: ["Midi"] });
  if (url.pathname === "/api/settings/midi") {
    if (route.request().method() === "POST") {
      const change = JSON.parse(route.request().postData());
      posts.push(change);
      Object.assign(midi, change);
    }
    return json(midi);
  }
  if (url.pathname === "/api/system/restart") { posts.push(url.search); return json({ restarting: true }); }
  if (url.pathname === "/api/settings/hardware") return route.fulfill({ status: 404 });
  if (url.pathname.startsWith("/api/")) return json({});
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") body = Buffer.concat([body, Buffer.from(`
window.__t = { serializePreset, undoLastAction, clock: applyMasterClockBroadcast, connections: () => connections };
`)]);
    return route.fulfill({ contentType: { ".js": "text/javascript", ".css": "text/css" }[path.extname(file)] || "text/html", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});
const check = (name) => console.log(`PASS  ${name}`);
const params = (id) => page.evaluate((w) => window.__t.serializePreset().pages.generator.widgets.find((x) => x.id === w).params, id);
const clock = (data) => page.evaluate((d) => window.__t.clock({ bpm: 100, maxBpm: 240, round: false, cc: -1, channel: -1, running: false, external: false, clockPresent: false, tempo: 100, ...d }), data);
const text = (selector) => page.$eval(selector, (x) => x.textContent.trim());

await page.goto("http://midi.test/");
await page.waitForFunction(() => window.__t && document.getElementById("o") && window.__t.connections().length === 1, null, { timeout: 8000 }).catch((e) => { throw new Error(`${e.message} ${errors}`); });
assert.deepEqual(await params("o"), { channel: 5, target: 3, cc1: 7, cc2: 11 });
await page.selectOption("#o select >> nth=0", "10");
assert.equal((await params("o")).channel, 10);
await page.waitForFunction(() => window.__sent.some((m) => m.widgetId === "o" && m.params.channel === 10));
await page.locator("#o input").first().fill("400");
await page.locator("#o input").first().press("Enter");
assert.equal((await params("o")).cc1, 127);
await page.evaluate(() => window.__t.undoLastAction());
await page.waitForFunction(() => document.querySelector("#o input")?.value === "7");
assert.equal((await params("o")).channel, 10);
await page.evaluate(() => window.__t.undoLastAction());
await page.waitForFunction(() => document.querySelector("#o select")?.value === "5");
assert.equal((await params("o")).cc1, 7);
check("MIDI-Out: settings are kept, limited, sent and undone");

await clock({});
await page.click("#transportBtn");
assert.deepEqual(await page.evaluate(() => window.__sent.filter((m) => m.widgetId === "@transport").map((m) => m.params)), [{ run: true }]);
assert.equal(await page.getAttribute("#transportBtn", "aria-pressed"), "false", "shows what the device says");
await clock({ running: true });
assert.equal(await page.getAttribute("#transportBtn", "aria-label"), "Stop");
await page.click("#transportBtn");
assert.equal(await page.evaluate(() => window.__sent.filter((m) => m.widgetId === "@transport").at(-1).params.run), false);
check("Play and Stop");

await clock({ external: true, clockPresent: true, tempo: 133.04 });
assert.equal(await text("#masterClockBpmLabel"), "133.0");
assert.equal(await page.isVisible("#masterClockNoClock"), false);
await page.click("#masterClockMeter");
assert.equal(await page.isDisabled("#masterClockPopoverInput"), true);
assert.equal(await text("#masterClockPopoverHint"), "MIDI clock");
assert.equal(await page.evaluate(() => window.__t.serializePreset().masterClock.bpm), 100, "the preset keeps its own tempo");
await clock({ external: true, tempo: 133.04 });
assert.equal(await page.isVisible("#masterClockNoClock"), true);
await clock({});
assert.equal(await text("#masterClockBpmLabel"), "100.00");
assert.equal(await page.isDisabled("#masterClockPopoverInput"), false);
await page.keyboard.press("Escape");
check("external clock: received tempo, locked slider, no clock");

await page.evaluate(() => document.getElementById("menuSettings").click());
await page.locator("#settingsMidiSection").waitFor();
assert.equal(await page.isVisible("#midiRestart"), false);
await page.locator("#midiSwitches label", { hasText: "Send clock" }).click();
await page.selectOption("#midiClockSource", "external");
await page.selectOption("#midiUsbPort", "midi");
await page.locator("#midiRestart").waitFor();
assert.deepEqual(posts, [{ sendClock: true }, { externalClock: true }, { computerPort: true }]);
if (process.env.SHOT) await page.screenshot({ path: process.env.SHOT });
await page.click("#midiRestart");
await page.waitForFunction(() => document.body.textContent.includes("The device restarts"));
assert.equal(posts.at(-1), "");
midi.computerPortActive = true;
midi.thru = true;
await page.evaluate(() => window.__ws.dispatchEvent(new MessageEvent("message", { data: '{"type":"midiSettings"}' })));
await page.locator("#midiFlashing").waitFor();
assert.equal(await page.isVisible("#midiRestart"), false);
assert.equal(await page.locator("#midiSwitches label", { hasText: "MIDI thru" }).locator("input").isChecked(), true, "changed on the display");
await page.click("#midiFlashing");
await page.waitForTimeout(100);
assert.equal(posts.at(-1), "?flashing=1");
check("Settings > MIDI & Clock");

assert.deepEqual(errors, []);
await browser.close();
