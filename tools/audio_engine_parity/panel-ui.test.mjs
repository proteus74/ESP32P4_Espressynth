// Rotary encoders, buttons and pots in the editor: Settings > Controls, Learn and Clear, values from the device. Needs no device.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const page = await browser.newPage({ viewport: { width: 1500, height: 1100 } });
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
const ui = (x, y) => ({ x, y, pageId: "generator" });
const control = (raw) => ({ cc: null, channel: null, raw, point1In: 0, point1Out: 0, point2In: 127, point2Out: 10 });
const preset = {
  schemaVersion: 4, masterClock: { bpm: 100 }, uiTabOrder: ["generator", "fx"],
  pages: { generator: { connections: [], widgets: [
    { id: "k", type: "knob", ui: ui(40, 40), params: { knobCount: 3, layers: [{ knobs: [control(10), control(20), control(30)], labels: ["A", "B", "C"] }], panel: [0, 5, 0] } },
    { id: "b", type: "button", ui: ui(400, 40), params: {} },
    { id: "u", type: "up-down-button", ui: ui(700, 40), params: {} },
    { id: "s", type: "switch", ui: ui(40, 500), params: {} },
    { id: "o", type: "output-switch", ui: ui(400, 500), params: {} },
  ] }, fx: { widgets: [], connections: [] } },
};
const controls = { auto: true, elements: [] };
const readings = {};
let refuse = "";
const posts = [], saves = [];
await page.route("http://panel.test/**", async (route) => {
  const url = new URL(route.request().url());
  const post = route.request().method() === "POST";
  const json = (body, status = 200) => route.fulfill({ status, contentType: "application/json", headers: { "X-Preset-Name": "Panel" }, body: JSON.stringify(body) });
  if (url.pathname === "/api/preset" && !post) return json(preset);
  if (url.pathname === "/api/preset") { saves.push(JSON.parse(route.request().postData())); return json({ ok: true }); }
  if (url.pathname === "/api/presets") return json({ presets: ["Panel"] });
  if (url.pathname === "/api/settings/controls") {
    if (!post) {
      return json({ ...controls, readings, adsActive: false, adsSaved: false, buses: [0],
        pins: [{ pin: 5 }, { pin: 20, analog: true }, { pin: 32 }, { pin: 33 }, { pin: 36 }, { pin: 53, analog: true, owner: "WM8960" }] });
    }
    if (refuse) return json({ error: refuse }, 400);
    const body = JSON.parse(route.request().postData());
    posts.push(body);
    Object.assign(controls, body);
    return json({ ok: true });
  }
  if (url.pathname === "/api/settings/hardware") return route.fulfill({ status: 404 });
  if (url.pathname.startsWith("/api/")) return json({});
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    const type = { ".html": "text/html", ".js": "text/javascript", ".css": "text/css", ".json": "application/json" }[path.extname(file)];
    if (path.basename(file) === "main.js") body = `${body}\nwindow.__t = { knobStates, switchStates, outputSwitchStates, panelBindings, getWidgetParams, applyWidgetParams, openKnobSettings, openButtonSettings, openUpDownButtonSettings, openSwitchSettings, openOutputSwitchSettings, editKnobSettingsStructure, removeWidget };`;
    return route.fulfill({ contentType: type || "application/octet-stream", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});
const check = (name) => console.log(`PASS  ${name}`);
const message = (data) => page.evaluate((d) => window.__ws.dispatchEvent(new MessageEvent("message", { data: JSON.stringify(d) })), data);
const panel = (n, turned, pressed = false, position = -1) => message({ type: "panel", n, turned, pressed, position });
const sentPanel = () => page.evaluate(() => window.__sent.splice(0).filter((m) => m.type === "paramUpdate" && "panel" in m.params).map((m) => [m.widgetId, m.params.panelIndex, m.params.panel]));
const params = (id, type) => page.evaluate(([i, t]) => window.__t.getWidgetParams(t, i), [id, type]);
const open = (name, id) => page.evaluate(([n, i]) => window.__t[n](i), [name, id]);
const value = (selector) => page.inputValue(selector);

await page.goto("http://panel.test/");
await page.waitForFunction(() => window.__t?.knobStates.has("k") && window.__t.outputSwitchStates.has("o"), null, { timeout: 8000 }).catch((e) => { throw new Error(`${e.message} ${errors}`); });

// Settings > Controls
await page.evaluate(() => document.getElementById("menuSettings").click());
await page.locator("#openPanelSettings").click();
const row = (n) => page.locator(`[data-panel="${n}"]`);
await page.click("#panelAdd");
assert.equal(posts.length, 0, "nothing is sent before the pins are selected");
const a = row(1).locator("select").nth(0), b = row(1).locator("select").nth(1);
await a.selectOption("32");
assert.equal(await b.locator('option[value="32"]').isDisabled(), true);
assert.equal(await b.locator('option[value="53"]').isDisabled(), true);
await b.selectOption("33");
await row(1).locator("select").nth(2).selectOption("36");
await page.waitForFunction(() => document.querySelectorAll('[data-panel="1"] select').length === 6);
assert.deepEqual([posts.at(-1).elements[0].a, posts.at(-1).elements[0].b, posts.at(-1).elements[0].button], [32, 33, 36]);
await page.selectOption("#panelAddType", "pot");
await page.click("#panelAdd");
const potPins = await row(2).locator("select").nth(0).locator("option").allTextContents();
assert.deepEqual(potPins, ["Select…", "GPIO20", "GPIO53 – WM8960"]);
await row(2).locator("select").nth(0).selectOption("20");
await row(2).locator("input[type=text]").fill("Cutoff pot");
await row(2).locator("input[type=text]").press("Tab");
await row(2).locator("summary strong", { hasText: "Cutoff pot" }).waitFor();
check("add an encoder and a pot, used and unsuitable pins are locked");

readings[2] = 0.93;
await row(2).getByRole("button", { name: "Calibrate" }).click();
await row(2).getByRole("button", { name: "Next" }).click();
await row(2).getByRole("button", { name: "Done" }).waitFor();
readings[2] = 0.04;
await row(2).getByRole("button", { name: "Done" }).click();
await row(2).getByRole("button", { name: "Calibrate" }).waitFor();
const pot = posts.at(-1).elements[1];
assert.deepEqual([pot.low, pot.high, pot.invert], [0.04, 0.93, true]);
check("calibrate finds the ends and the direction");

await panel(1, 3);
assert.equal(await row(1).locator(".panel-live b").textContent(), "▶ 3");
await panel(2, 0, false, 63.5);
assert.equal(await row(2).locator(".panel-live b").textContent(), "64");
if (process.env.SHOT) await page.screenshot({ path: `${process.env.SHOT}-panel.png` });
refuse = "Panel 1: GPIO5 is already used by LED";
await row(1).locator("select").nth(0).selectOption("5");
await page.locator("#panelError", { hasText: "GPIO5 is already used" }).waitFor();
assert.equal(await a.inputValue(), "32", "the old pin comes back");
refuse = "";
check("live view, a refused change is taken back");
await page.click("#panelSettingsClose");
await page.click("#settingsCancel");

// Learn, Clear and the preset
await sentPanel();
await open("openKnobSettings", "k");
const cc = (i) => page.locator(`#knobSettingsGrid [data-knob-index="${i}"] [data-knob-field="cc"]`);
assert.equal(await cc(1).textContent(), "Panel 5", "from the preset");
await cc(0).click();
await panel(1, 0, true);
assert.equal(await cc(0).textContent(), "Waiting…", "a push does not teach a knob");
await panel(1, -1);
assert.equal(await cc(0).textContent(), "Panel 1");
assert.deepEqual(await sentPanel(), [["k", 1, 1]]);
await cc(0).click();
await message({ type: "midi", time: 0, port: "x", message: "", midiType: "control_change", control: 74, channel: 0, value: 5 });
assert.equal(await cc(0).textContent(), "P1 + 74 (Ch 1)");
await page.evaluate(() => window.__t.editKnobSettingsStructure("k", 0, "down"));
assert.deepEqual((await params("k", "knob")).panel.slice(0, 3), [5, 1, 0]);
await cc(1).click({ button: "right" });
await page.locator('#knobCcContextMenu [data-action="unlearn"]').click();
assert.equal(await cc(1).textContent(), "Learn");
await page.evaluate(() => window.__t.editKnobSettingsStructure("k", 0, "delete"));
assert.equal((await params("k", "knob")).panel, undefined, "nothing learned, no field");
await page.click("#knobSettingsCancel");
check("Knob: learn, both sources, move, clear, delete");

await open("openButtonSettings", "b");
const buttonCc = page.locator('#buttonSettingsGrid [data-button-index="0"] [data-button-field="cc"]');
await buttonCc.click();
await panel(1, 1);
assert.equal(await buttonCc.textContent(), "Waiting…");
await panel(1, 0, true);
assert.equal(await buttonCc.textContent(), "Panel 1");
await page.click("#buttonSettingsCancel");
await open("openUpDownButtonSettings", "u");
await page.click("#upDownButtonLearnUpBtn");
await panel(1, 1);
assert.equal(await value("#upDownButtonCcUpDisplay"), "Panel 1 (turn)");
await page.click("#upDownButtonLearnDownBtn");
await panel(3, 0, true);
assert.equal(await value("#upDownButtonCcDownDisplay"), "Panel 1 (turn) + Panel 3");
assert.deepEqual((await params("u", "up-down-button")).panel, [1, 0, 3]);
await page.click("#upDownButtonClearDownBtn");
assert.equal((await params("u", "up-down-button")).panel, undefined);
await page.click("#upDownButtonSettingsCancel");
for (const [name, id, type] of [["Switch", "s", "switch"], ["OutputSwitch", "o", "output-switch"]]) {
  const prefix = name[0].toLowerCase() + name.slice(1);
  await open(`open${name}Settings`, id);
  await page.click(`#${prefix}LearnBtn`);
  await panel(3, 0, true);
  assert.equal(await value(`#${prefix}CcDisplay`), "Panel 3");
  assert.deepEqual((await params(id, type)).panel, [3]);
  if (id === "o") {
    await page.click(`#${prefix}ClearBtn`);
    assert.equal(await value(`#${prefix}CcDisplay`), "");
  }
  await page.click(`#${prefix}SettingsCancel`);
}
check("Button, Up/Down Button and both switches: learn and clear");

// What the device does by itself
await page.evaluate(() => { window.__sent.length = 0; });
await message({ type: "deviceParamUpdate", widgetId: "k", params: { knobIndex: 1, raw: 42.37 } });
await message({ type: "deviceParamUpdate", widgetId: "s", params: { selectIn2: true } });
await message({ type: "deviceParamUpdate", widgetId: "o", params: { selectOut2: true } });
await message({ type: "deviceParamUpdate", widgetId: "k", params: { panelIndex: 2, panel: 7 } });
assert.deepEqual(await page.evaluate(() => [window.__t.knobStates.get("k").layers[0].controls[0].raw, window.__t.switchStates.get("s").selectIn2, window.__t.outputSwitchStates.get("o").selectOut2]), [42.37, true, true]);
assert.deepEqual((await params("k", "knob")).panel.slice(0, 2), [0, 7]);
await message({ type: "panelClear", n: 7 });
assert.equal((await params("k", "knob")).panel, undefined);
assert.equal(await page.evaluate(() => window.__sent.filter((m) => m.type === "paramUpdate").length), 0, "nothing goes back to the device");
check("values and assignments from the device");

// Global MIDI Controls
await page.evaluate(() => document.getElementById("globalMidiSettingsOverlay").classList.remove("hidden"));
await page.click('[data-global-learn="bpm"]');
await panel(1, 2);
await page.waitForFunction(() => document.getElementById("globalMidiBpmDisplay").value === "Panel 1");
assert.equal(posts.at(-1).elements[0].turn, "tempo");
await page.click('[data-global-learn="next"]');
await panel(1, 0, true);
await page.waitForFunction(() => document.getElementById("globalMidiNextDisplay").value === "Panel 1");
assert.equal(posts.at(-1).elements[0].press, "nextPreset");
await page.click('[data-global-clear="bpm"]');
await page.waitForFunction(() => document.getElementById("globalMidiBpmDisplay").value === "");
assert.equal(posts.at(-1).elements[0].turn, "auto");
check("tempo and next preset");
await page.evaluate(() => window.__t.removeWidget("s"));
assert.equal(await page.evaluate(() => window.__t.panelBindings.has("s")), false);
assert.deepEqual(errors, []);
await browser.close();
console.log("PASS panel controls in the editor");
