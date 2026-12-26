import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const page = await browser.newPage();
const errors = [];
page.on("pageerror", error => errors.push(error.message));
await page.addInitScript(() => {
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    readyState = 1;
    send(value) { (window.__wsMessages ||= []).push(JSON.parse(value)); }
    close() {}
  };
});
await page.route("http://master-volume.test/**", async route => {
  const url = new URL(route.request().url());
  if (url.pathname.startsWith("/api/")) {
    const data = url.pathname === "/api/preset" ? { schemaVersion: 4, widgets: [], connections: [] }
      : url.pathname === "/api/presets" ? { presets: [] } : url.pathname === "/api/settings/device" ? { volume: 0.25, volumeCc: -1, volumeChannel: -1 } : [];
    return route.fulfill({ contentType: "application/json", body: JSON.stringify(data) });
  }
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") body = Buffer.concat([body, Buffer.from(`
window.__volumeTest = { createWidget, serializePreset, applyPresetData, applyGlobalMidiDeviceSettings,
 routeMidiToGlobalMidiControls, setManualMasterVolume, applyControllers, refreshControlGraph,
 connect(fromId, toId) { connections.push({ id: 'volume-' + connections.length,
 from: { widgetId: fromId, portId: 'value' }, to: { widgetId: toId, portId: 'in' } }); } };
`)]);
    return route.fulfill({ contentType: file.endsWith(".js") ? "text/javascript" : file.endsWith(".css") ? "text/css" : "text/html", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});
try {
  await page.goto("http://master-volume.test/");
  await page.waitForFunction(() => window.__volumeTest && !document.getElementById("audioStartBtn")?.disabled);
  const result = await page.evaluate(() => {
    const t = window.__volumeTest;
    const first = t.createWidget("master-volume", "Master Volume", 20, 20).id;
    const second = t.createWidget("master-volume", "Master Volume", 350, 20).id;
    const debug = t.createWidget("debug", "Voltage", 600, 20).id;
    t.connect(first, debug);
    t.refreshControlGraph();
    const read = () => ({ sliders: [first, second].map(id => {
      const el = document.getElementById(id).querySelector('.master-volume-body input');
      return { value: Number(el.value), disabled: el.disabled };
    }), cv: Number(document.getElementById(debug).querySelector('[data-role="debug-value"]').textContent),
    settingsDisabled: document.getElementById('masterVolumeInput').disabled });
    const initial = read();
    const slider = document.getElementById(first).querySelector('input');
    slider.value = '3'; slider.dispatchEvent(new Event('input'));
    const manual = read();
    const hint = () => !document.getElementById('masterVolumePopoverHint').hidden;
    t.applyGlobalMidiDeviceSettings({ volume: 0.3, volumeCc: 0, volumeChannel: 0 });
    const learned = { ...read(), hint: hint() };
    // A learned controller does not lock the sliders: the last writer wins.
    t.setManualMasterVolume(1);
    const manualWhileLearned = read();
    // The device applies the controller (soft takeover) and reports the result; the browser only learns from a CC.
    t.routeMidiToGlobalMidiControls({ type: 'midi', midiType: 'control_change', channel: 0, control: 0, value: 0 });
    const ccInBrowser = read();
    const midi = [[0, -1], [1, 0], [64 / 127, 1]].map(([volume, volumeDirection]) => {
      t.applyControllers({ volume, volumeDirection });
      const arrow = document.getElementById('masterVolumeArrow');
      return { ...read(), arrow: arrow.hidden ? '' : arrow.textContent };
    });
    const preset = t.serializePreset();
    const saved = Object.values(preset.pages).flatMap(p => p.widgets).filter(w => w.type === 'master-volume').map(w => w.params);
    t.applyPresetData(preset);
    const restored = Array.from(document.querySelectorAll('[data-widget-type="master-volume"] input')).map(el => Number(el.value));
    t.applyGlobalMidiDeviceSettings({ volume: 0.5, volumeCc: -1, volumeChannel: -1 });
    t.setManualMasterVolume(0.7);
    const cleared = Array.from(document.querySelectorAll('[data-widget-type="master-volume"] input')).map(el => ({ value: Number(el.value), disabled: el.disabled }));
    const sent = window.__wsMessages.filter(m => m.widgetId === '@deviceSettings').map(m => m.params);
    return { initial, manual, learned, manualWhileLearned, ccInBrowser, midi, saved, restored, cleared, sent, hintCleared: hint() };
  });
  const state = (v, disabled) => ({ sliders: [{ value: v, disabled }, { value: v, disabled }], cv: v, settingsDisabled: disabled });
  assert.deepEqual(result.initial, state(2.5, false));
  assert.deepEqual(result.manual, state(3, false));
  assert.deepEqual(result.learned, { ...state(3, false), hint: true });
  assert.deepEqual(result.manualWhileLearned, state(10, false));
  assert.deepEqual(result.ccInBrowser, state(10, false));
  assert.deepEqual(result.midi.slice(0, 2), [{ ...state(0, false), arrow: '\u2193' }, { ...state(10, false), arrow: '' }]);
  assert.ok(Math.abs(result.midi[2].sliders[0].value - 640 / 127) < 0.01);
  assert.equal(result.midi[2].arrow, '\u2191');
  assert.deepEqual(result.saved, [{}, {}]);
  assert.ok(result.restored.every(v => Math.abs(v - 640 / 127) < 0.01));
  assert.deepEqual(result.cleared, [{ value: 7, disabled: false }, { value: 7, disabled: false }]);
  assert.deepEqual(errors, []);
  assert.equal(result.hintCleared, false);
  // The slider sends a live value while it moves; a set value without "live" is the one the device stores.
  assert.deepEqual(result.sent, [{ volume: 0.3, live: true }, { volume: 1 }, { volume: 0.7 }]);
  console.log('PASS Master Volume: startup value, shared sliders, 0-10 V routing, last writer wins with a learned CC, controller values and takeover arrow from the device, clear and preset round-trip');
} finally {
  await browser.close();
}
