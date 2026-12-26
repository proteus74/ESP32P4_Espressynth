// Keyboard bar of the editor (mouse, computer keyboard, hold, strips) and the Keyboard and Pads
// elements of the display layout editor. Needs no device.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const page = await browser.newPage({ viewport: { width: 1440, height: 1000 }, locale: "en-US" });
const errors = [];
page.on("pageerror", (error) => errors.push(error.message));
await page.addInitScript(() => {
  window.__sent = [];
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    constructor() {
      super();
      this.readyState = 1;
      window.__socket = this;
    }
    send(text) {
      const message = JSON.parse(text);
      if (message.type === "midiTest") window.__sent.push([message.midiType, message.channel, message.note, message.velocity]);
    }
    close() {}
  };
});
const preset = {
  schemaVersion: 4, uiPages: [{ id: "generator", title: "Source" }],
  pages: { generator: { widgets: [{ id: "widget-100", type: "const", label: "CV", ui: { x: 200, y: 200 }, params: { value: 1 } }], connections: [] }, fx: { widgets: [], connections: [] } },
};
await page.route("http://keys.test/**", async (route) => {
  const url = new URL(route.request().url());
  if (url.pathname === "/api/preset") return route.fulfill({ contentType: "application/json", headers: { "X-Preset-Name": "One" }, body: JSON.stringify(preset) });
  if (url.pathname === "/api/presets") return route.fulfill({ contentType: "application/json", body: JSON.stringify({ presets: ["One"] }) });
  if (url.pathname.startsWith("/api/")) return route.fulfill({ contentType: "application/json", body: "[]" });
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") body = Buffer.concat([body, Buffer.from("\nwindow.__keysTest = { serializePreset, selection: () => [...selectedWidgetIds] };\n")]);
    return route.fulfill({ contentType: { ".js": "text/javascript", ".css": "text/css" }[path.extname(file)] || "text/html", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});

const sent = () => page.evaluate(() => window.__sent.splice(0));
const key = (note) => page.locator(`.keyboard-bar-key[data-note="${note}"]`);
const spot = async (note, part = 0.9) => {
  const box = await key(note).boundingBox();
  return [box.x + box.width / 2, box.y + box.height * part];
};
const bar = page.locator("#keyboardBar");

try {
  await page.goto("http://keys.test/");
  await page.waitForFunction(() => window.__keysTest?.serializePreset().pages.generator.widgets.some((w) => w.id === "widget-100"));

  // Closed: the letters are not notes.
  await page.keyboard.press("a");
  assert.deepEqual(await sent(), []);
  assert.equal(await bar.isVisible(), false);
  await page.locator("#keyboardBtn").click();
  assert.equal(await bar.isVisible(), true);
  assert.equal(await page.locator("#menuShowKeyboard").isChecked(), true);
  assert.equal(await page.locator(".keyboard-bar-key").count(), 36);

  // Computer keyboard: chord, no auto repeat, octave, Ctrl shortcuts stay shortcuts.
  await page.keyboard.down("a");
  await page.keyboard.down("a");
  await page.keyboard.down("e");
  assert.deepEqual(await page.evaluate(() => [...document.querySelectorAll(".keyboard-bar-key.lit")].map((n) => n.dataset.note)), ["60", "63"]);
  await page.keyboard.up("a");
  await page.keyboard.up("e");
  assert.deepEqual(await sent(), [["note_on", 0, 60, 100], ["note_on", 0, 63, 100], ["note_off", 0, 60, 0], ["note_off", 0, 63, 0]]);
  await page.keyboard.down("a");
  await page.keyboard.press("x");
  await page.keyboard.up("a"); // still the note it started
  await page.keyboard.press("a");
  assert.deepEqual((await sent()).map((m) => m[2]), [60, 60, 72, 72]);
  await page.keyboard.press("z");
  await page.keyboard.press("Control+a");
  assert.deepEqual(await sent(), []);
  assert.ok((await page.evaluate(() => window.__keysTest.selection())).includes("widget-100"));

  // Not while typing, not behind a dialog.
  await page.locator("#widgetSearch, input[type=text]:visible, input[type=search]:visible").first().click().catch(() => {});
  await page.evaluate(() => { const i = document.createElement("input"); i.id = "probe"; document.body.append(i); i.focus(); });
  await page.keyboard.press("a");
  assert.deepEqual(await sent(), []);
  await page.evaluate(() => document.getElementById("probe").remove());

  // Mouse: louder at the lower end, glissando, note off outside.
  let [x, y] = await spot(48, 0.95);
  await page.mouse.move(x, y);
  await page.mouse.down();
  await page.mouse.move(...(await spot(50, 0.95)));
  await page.mouse.up();
  const slide = await sent();
  assert.deepEqual(slide.map((m) => [m[0], m[2]]), [["note_on", 48], ["note_off", 48], ["note_on", 50], ["note_off", 50]]);
  assert.ok(slide[0][3] > 115);
  await page.mouse.click(...(await spot(49, 0.05)));
  assert.ok((await sent())[0][3] < 45);

  // Hold: sounds until pressed again; switching it off ends the rest.
  const hold = page.getByRole("button", { name: "Hold", exact: true });
  await hold.click();
  await page.mouse.click(...(await spot(52)));
  await page.mouse.click(...(await spot(55)));
  await page.mouse.click(...(await spot(52)));
  assert.deepEqual((await sent()).map((m) => [m[0], m[2]]), [["note_on", 52], ["note_on", 55], ["note_off", 52]]);
  await hold.click();
  assert.deepEqual(await sent(), [["note_off", 0, 55, 0]]);

  // Strips: the bend springs back, the modulation stays.
  const strip = async (n) => { const b = await page.locator(".keyboard-bar-strip").nth(n).boundingBox(); return [b.x + b.width / 2, b.y, b.height]; };
  let [sx, sy, sh] = await strip(0);
  await page.mouse.move(sx, sy + sh / 2);
  await page.mouse.down();
  await page.mouse.move(sx, sy + 2);
  await page.waitForFunction(() => window.__sent.length > 0);
  await page.mouse.up();
  await page.waitForFunction(() => window.__sent.at(-1)[2] === 0 && window.__sent.at(-1)[3] === 64);
  const bends = await sent();
  assert.ok(bends.every((m) => m[0] === "pitch_bend") && bends[0][3] > 110);
  [sx, sy, sh] = await strip(1);
  await page.mouse.click(sx, sy + sh / 2);
  await page.waitForFunction(() => window.__sent.length > 0);
  const [mod] = await sent();
  assert.deepEqual(mod.slice(0, 3), ["cc", 0, 1]);
  assert.ok(Math.abs(mod[3] - 64) < 4);

  // Another channel; the notes end when the window loses the focus, and with a preset change.
  await page.locator("#keyboardBar select").selectOption("9");
  await page.keyboard.down("s");
  await page.evaluate(() => window.dispatchEvent(new Event("blur")));
  await page.keyboard.up("s");
  assert.deepEqual(await sent(), [["note_on", 9, 62, 100], ["note_off", 9, 62, 0]]);
  await page.keyboard.down("s");
  await page.evaluate(() => window.__socket.dispatchEvent(new MessageEvent("message", { data: JSON.stringify({ type: "presetChanged", name: "One" }) })));
  assert.equal((await sent()).at(-1)[0], "note_off");
  await page.keyboard.up("s");

  // Remembered; the German layout swaps the labels, never the positions.
  await page.reload();
  await page.waitForFunction(() => window.__keysTest?.serializePreset().pages.generator.widgets.some((w) => w.id === "widget-100"));
  assert.equal(await bar.isVisible(), true);
  assert.equal(await page.locator("#keyboardBar select").inputValue(), "9");
  assert.equal(await key(68).locator(".keyboard-bar-pc").textContent(), "Y");
  await page.evaluate(() => document.dispatchEvent(new KeyboardEvent("keydown", { code: "KeyY", key: "z", bubbles: true })));
  assert.equal(await key(68).locator(".keyboard-bar-pc").textContent(), "Z");
  await page.evaluate(() => document.dispatchEvent(new KeyboardEvent("keyup", { code: "KeyY", key: "z", bubbles: true })));
  if (process.env.SHOT_KEYS) await page.screenshot({ path: process.env.SHOT_KEYS });
  await sent();

  // ---- Layout editor ----
  await page.locator("#lcdLayoutBtn").click();
  const editor = page.locator(".lcd-layout-overlay");
  await editor.getByRole("button", { name: "Keyboard", exact: true }).click();
  const property = (name) => editor.locator(".lcd-layout-property", { has: page.locator(`span:text-is("${name}")`) }).locator("input, select").first();
  await property("Lowest key").selectOption("36");
  await property("Octaves").selectOption("3");
  await property("MIDI channel").fill("5");
  await property("MIDI channel").press("Enter");
  await property("Velocity").selectOption("fixed");
  await editor.getByRole("button", { name: "Pads", exact: true }).first().click();
  assert.equal(await editor.locator(".lcd-layout-pads .lcd-layout-text").first().textContent(), "Kick");
  await property("Pad").selectOption("2");
  await property("Pad note").selectOption("39"); // the name of the instrument follows
  assert.equal(await property("Pad name").inputValue(), "Clap");
  await property("Pad name").fill("My Clapsä hm!!");
  await property("Pad note").selectOption("40"); // an own name stays
  if (process.env.SHOT_KEYS) await page.screenshot({ path: process.env.SHOT_KEYS.replace(".png", "-layout.png") });
  await page.keyboard.press("Escape").catch(() => {});
  await editor.getByRole("button", { name: "Pads", exact: true }).first().click();
  await property("Play").selectOption("scale");
  await property("Lowest note").selectOption("50");
  await property("Scale").selectOption("5");
  assert.deepEqual(await editor.locator(".lcd-layout-pads").nth(1).locator(".lcd-layout-text").evaluateAll((n) => n.slice(0, 6).map((x) => x.textContent)), ["D3", "E3", "F#3", "A3", "B3", "D4"]);
  await editor.getByRole("button", { name: "Pads", exact: true }).first().click();
  assert.equal(await editor.getByText("Limit of 4 keyboards and pads reached.").count(), 1);
  assert.deepEqual(await sent(), []); // the editor's own keys play nothing
  await editor.getByRole("button", { name: /^(Save|Apply)/ }).first().click();
  await page.waitForFunction(() => window.__keysTest.serializePreset().lcdLayouts?.length === 1);
  const { items } = (await page.evaluate(() => window.__keysTest.serializePreset())).lcdLayouts[0];
  const keyboard = items.find((i) => i.t === "keys");
  assert.deepEqual([keyboard.first, keyboard.oct, keyboard.ch, keyboard.vel], [36, 3, 5, "fixed"]);
  const [drums, scale] = items.filter((i) => i.t === "pads");
  assert.deepEqual([drums.notes[2], drums.names[2], drums.names[0]], [40, "My Claps h", "Kick"]);
  assert.deepEqual([scale.mode, scale.first, scale.scale], ["scale", 50, 5]);

  assert.deepEqual(errors, []);
  console.log("PASS keyboard bar and the display's keyboard and pads elements");
} finally {
  await browser.close();
}
