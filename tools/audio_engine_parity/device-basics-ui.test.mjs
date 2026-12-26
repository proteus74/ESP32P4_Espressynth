// Program numbers, controllers with soft takeover, the network address and the crash report in the editor. Needs no device.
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
const dialogs = [];
page.on("dialog", (dialog) => { dialogs.push(dialog.message()); dialog.accept(); });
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
  pages: { generator: { widgets: [{ id: "v", type: "voltmeter", ui, params: {} }], connections: [] }, fx: { widgets: [], connections: [] } },
};
const programs = {};
let crash = { present: true, seen: false, dump: true, title: "The firmware crashed", detail: "assert failed", task: "main", version: "0.45 (abc)", pc: "0x40001234", ra: "0x40005678", cause: "0x00000002", address: "0x00000000" };
let address = "espressynth.local";
const midi = { computerPort: false, externalClock: false, sendClock: false, sendPlayed: false, thru: false, ccFeedback: false, hasComputerPort: true, computerPortActive: false, programChange: false, programChannel: 0 };
const posts = [];
await page.route("http://midi.test/**", async (route) => {
  const url = new URL(route.request().url());
  const json = (body) => route.fulfill({ contentType: "application/json", headers: { "X-Preset-Name": "Midi" }, body: JSON.stringify(body) });
  if (url.pathname === "/api/preset" && route.request().method() === "GET") return json(preset);
  if (url.pathname === "/api/presets") return json({ presets: ["Bass", "Midi", "Pad"] });
  if (url.pathname === "/api/settings/midi") {
    if (route.request().method() === "POST") {
      const change = JSON.parse(route.request().postData());
      posts.push(change);
      Object.assign(midi, change);
    }
    return json(midi);
  }
  if (url.pathname === "/api/programs") {
    if (route.request().method() === "POST") {
      const change = JSON.parse(route.request().postData());
      posts.push(change);
      if (change.numberAll) ["Bass", "Midi", "Pad"].forEach((name, i) => { programs[i + 1] = name; });
      else {
        for (const number of Object.keys(programs)) if (programs[number] === change.name) delete programs[number];
        if (change.number) programs[change.number] = change.name;
      }
    }
    return json({ programs });
  }
  if (url.pathname === "/api/crash") {
    if (route.request().method() === "POST") {
      const change = JSON.parse(route.request().postData());
      posts.push(change);
      crash = change.delete ? { present: false } : { ...crash, ...change };
    }
    return json(crash);
  }
  if (url.pathname === "/api/settings/device") return json({ name: "", address, volume: 0.5, volumeCc: 7, volumeChannel: 0 });
  if (url.pathname === "/api/system/restart") { posts.push(url.search); return json({ restarting: true }); }
  if (url.pathname === "/api/settings/hardware") return route.fulfill({ status: 404 });
  if (url.pathname.startsWith("/api/")) return json({});
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") body = Buffer.concat([body, Buffer.from(`
window.__t = { serializePreset, connections: () => connections };
`)]);
    return route.fulfill({ contentType: { ".js": "text/javascript", ".css": "text/css" }[path.extname(file)] || "text/html", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});
const check = (name) => console.log(`PASS  ${name}`);
const text = (selector) => page.$eval(selector, (x) => x.textContent.trim());
const message = (data) => page.evaluate((d) => window.__ws.dispatchEvent(new MessageEvent("message", { data: JSON.stringify(d) })), data);
const openSettings = () => page.evaluate(() => document.getElementById("menuSettings").click());

await page.goto("http://midi.test/");
await page.waitForFunction(() => window.__t && document.getElementById("v"), null, { timeout: 8000 }).catch((e) => { throw new Error(`${e.message} ${errors}`); });
await page.locator("#crashNotice").waitFor();
assert.equal(await text("#crashNoticeText"), "The firmware crashed. The device restarted by itself.");
await page.click("#crashNoticeDetails");
await page.locator("#settingsCrashSection").waitFor();
assert.equal(await page.isVisible("#crashNotice"), false);
assert.deepEqual(posts.splice(0), [{ seen: true }]);
assert.equal(await text("#crashTitle"), "The firmware crashed: assert failed");
assert.match(await text("#crashFacts"), /0\.45 \(abc\).*main.*0x40001234/);
assert.equal(await page.isVisible("#crashDump"), true);
if (process.env.SHOT) await page.screenshot({ path: `${process.env.SHOT}-crash.png` });
await page.click("#crashDelete");
await page.locator("#settingsCrashSection").waitFor({ state: "hidden" });
assert.deepEqual(posts.splice(0), [{ delete: true }]);
check("crash report: notice once, details, delete");

const number = (name) => page.locator(`#programTable input[aria-label="Program number of ${name}"]`);
await page.click("#programNumbers summary");
await page.locator("#midiSwitches label", { hasText: "Program Change selects preset" }).click();
await page.selectOption("#midiProgramChannel", "16");
await number("Pad").fill("5");
await number("Pad").press("Enter");
await page.waitForFunction(() => document.querySelectorAll("#programTable input")[2].dataset.saved === "5");
await page.waitForTimeout(100);
await number("Bass").fill("5"); // taken: the question is accepted
await number("Bass").press("Enter");
await page.waitForFunction(() => document.querySelectorAll("#programTable input")[2].value === "" && document.querySelectorAll("#programTable input")[0].value === "5");
assert.match(dialogs.at(-1), /5 belongs to “Pad”.*“Bass”/);
await number("Midi").fill("129");
await number("Midi").press("Enter");
assert.equal(await number("Midi").inputValue(), "", "outside 1 to 128");
await page.click("#programNumberAll");
await page.waitForFunction(() => document.querySelectorAll("#programTable input")[1].value === "2");
await number("Midi").fill("");
await number("Midi").press("Enter");
await page.waitForFunction(() => document.querySelectorAll("#programTable input")[1].value === "");
assert.deepEqual(posts.splice(0), [{ programChange: true }, { programChannel: 16 }, { name: "Pad", number: 5 }, { name: "Bass", number: 5 }, { numberAll: true }, { name: "Midi", number: 0 }]);
programs[2] = "Midi";
await message({ type: "programsChanged" });
await page.waitForFunction(() => document.querySelectorAll("#programTable input")[1].value === "2");
await number("Midi").scrollIntoViewIfNeeded();
if (process.env.SHOT) await page.screenshot({ path: `${process.env.SHOT}-programs.png` });
check("Program Change: switch, channel, table, number taken, number all");

assert.equal(await text("#deviceAddress"), "Address in the network: http://espressynth.local");
await page.fill("#deviceNameInput", "Studio");
address = "studio.local";
await page.click("#settingsSave");
await page.waitForFunction(() => document.getElementById("toast").textContent === "New address: http://studio.local");
check("network address and the new one after renaming");

await message({ type: "midi", midiType: "control_change", control: 7, channel: 0, value: 127, port: "x", message: "", time: "" });
assert.equal(await text("#masterVolumeMeterValue"), "50%", "a controller that has not caught changes nothing");
await message({ type: "controllers", bpm: 100, volume: 0.5, tempoDirection: 0, volumeDirection: -1 });
assert.equal(await text("#masterVolumeArrow"), "↓");
assert.equal(await page.isVisible("#masterClockArrow"), false);
if (process.env.SHOT) await page.screenshot({ path: `${process.env.SHOT}-arrow.png` });
await message({ type: "controllers", bpm: 120, volume: 0.75, tempoDirection: 1, volumeDirection: 0 });
assert.equal(await text("#masterVolumeMeterValue"), "75%");
assert.equal(await page.isVisible("#masterVolumeArrow"), false);
assert.equal(await text("#masterClockArrow"), "↑");
assert.equal(await text("#masterClockBpmLabel"), "120.00");
assert.equal(await page.evaluate(() => window.__sent.some((m) => m.widgetId === "@masterClock" || m.params?.volume !== undefined)), false, "nothing is sent back");
check("controllers: values from the device and the arrows");

assert.deepEqual(errors, []);
await browser.close();
