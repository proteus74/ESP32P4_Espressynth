// Edit menu and canvas shortcuts, undo history per preset, error toasts and help pages. Needs no device.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const page = await browser.newPage({ viewport: { width: 1440, height: 1000 } });
const errors = [];
page.on("pageerror", (error) => errors.push(error.message));
await page.addInitScript(() => {
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    readyState = 1;
    send() {}
    close() {}
  };
});

const preset = (value) => ({
  schemaVersion: 4,
  uiPages: [{ id: "generator", title: "Source" }],
  pages: {
    generator: {
      widgets: [
        { id: "widget-100", type: "const", label: "CV", ui: { x: 200, y: 200 }, params: { value } },
        { id: "widget-101", type: "gain", label: "VCA", ui: { x: 500, y: 300 }, params: { amount: 7, curve: 5, global: false } },
      ],
      connections: [{ id: "conn-1", from: { widgetId: "widget-100", portId: "value" }, to: { widgetId: "widget-101", portId: "amount" } }],
    },
    fx: { widgets: [], connections: [] },
  },
});
let rejectSave = false;
await page.route("http://edit.test/**", async (route) => {
  const url = new URL(route.request().url());
  const name = url.searchParams.get("name");
  if (url.pathname === "/api/preset" && route.request().method() === "POST") {
    return rejectSave ? route.fulfill({ status: 400, contentType: "text/html", body: "not enough space" }) : route.fulfill({ body: "{}" });
  }
  if (url.pathname === "/api/preset/select" && name === "Broken") {
    return route.fulfill({ status: 404, contentType: "text/html", body: "preset not found" });
  }
  if (url.pathname === "/api/preset") {
    return route.fulfill({ contentType: "application/json", headers: { "X-Preset-Name": name || "One" }, body: JSON.stringify(preset(name === "Two" ? 2 : 1)) });
  }
  if (url.pathname === "/api/presets") return route.fulfill({ contentType: "application/json", body: JSON.stringify({ presets: ["One", "Two", "Broken"] }) });
  if (url.pathname.startsWith("/api/")) return route.fulfill({ contentType: "application/json", body: "[]" });
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") {
      body = Buffer.concat([body, Buffer.from("\nwindow.__editTest = { serializePreset, selection: () => [...selectedWidgetIds] };\n")]);
    }
    const type = { ".js": "text/javascript", ".css": "text/css" }[path.extname(file)] || "text/html";
    return route.fulfill({ contentType: type, body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});

const editable = (type) => !["audio-output-link", "audio-input-link"].includes(type);
const widgets = async () => (await page.evaluate(() => window.__editTest.serializePreset())).pages.generator.widgets.filter((w) => editable(w.type));
const ids = async () => (await widgets()).map((w) => w.id).sort();
const at = async (id) => { const w = (await widgets()).find((x) => x.id === id); return [w.ui.x, w.ui.y]; };
const selection = () => page.evaluate(() => window.__editTest.selection().sort());
const edit = page.locator(".menu-item", { has: page.locator("#menuAddPage") });
const openEdit = () => edit.locator(":scope > span").click();
const enabled = async (...names) => {
  await openEdit();
  const result = {};
  for (const name of names) result[name] = await page.locator(`#menu${name}`).isEnabled();
  await openEdit();
  return result;
};
const menu = async (name) => { await openEdit(); await page.locator(`#menu${name}`).click(); };
const clearSelection = () => page.mouse.click(900, 900);
const settle = () => page.waitForTimeout(150);

try {
  await page.goto("http://edit.test/");
  await page.waitForFunction(() => document.getElementById("widget-101"));
  await settle();
  await clearSelection();

  assert.deepEqual(await enabled("Undo", "Redo", "Copy", "Paste", "Duplicate", "SelectAll", "Delete"),
    { Undo: false, Redo: false, Copy: false, Paste: false, Duplicate: false, SelectAll: true, Delete: false });
  assert.equal(await edit.locator(".dropdown button").first().getAttribute("id"), "menuEditLcdLayout");

  // Arrow keys: one undo step for a run of key presses.
  await page.locator("#widget-100 .widget-instance-label").click();
  assert.deepEqual(await selection(), ["widget-100"]);
  const [x, y] = await at("widget-100");
  for (const key of ["ArrowRight", "ArrowRight", "ArrowDown", "Shift+ArrowLeft"]) await page.keyboard.press(key);
  assert.deepEqual(await at("widget-100"), [x + 39, y + 20]);
  await page.keyboard.press("Control+z");
  await settle();
  assert.deepEqual(await at("widget-100"), [x, y]);
  await page.keyboard.press("Control+y");
  await settle();
  assert.deepEqual(await at("widget-100"), [x + 39, y + 20]);
  await menu("Undo");
  await settle();
  assert.deepEqual(await at("widget-100"), [x, y]);

  // Select all, delete, undo, redo through the menu.
  await menu("SelectAll");
  assert.ok((await selection()).includes("widget-100") && (await selection()).includes("widget-101"));
  assert.deepEqual(await enabled("Copy", "Duplicate", "Delete"), { Copy: true, Duplicate: true, Delete: true });
  await menu("Delete");
  assert.deepEqual(await ids(), []);
  await menu("Undo");
  await settle();
  assert.deepEqual(await ids(), ["widget-100", "widget-101"]);
  await menu("Redo");
  await settle();
  assert.deepEqual(await ids(), []);
  await page.keyboard.press("Control+z");
  await settle();

  // Duplicate keeps the cable and selects the copy.
  await page.keyboard.press("Control+a");
  await page.keyboard.press("Control+d");
  const copies = (await ids()).filter((id) => !["widget-100", "widget-101"].includes(id));
  assert.equal(copies.length, 2);
  assert.deepEqual(await selection(), copies);
  const all = await page.evaluate(() => window.__editTest.serializePreset().pages.generator.connections);
  assert.equal(all.filter((c) => copies.includes(c.from.widgetId) && copies.includes(c.to.widgetId)).length, 1);
  await page.keyboard.press("Delete");
  assert.deepEqual(await ids(), ["widget-100", "widget-101"]);

  // Copy and Paste through the menu.
  await page.locator("#widget-100 .widget-instance-label").click();
  await menu("Copy");
  assert.equal((await enabled("Paste")).Paste, true);
  await menu("Paste");
  assert.equal(await page.locator(".widget-paste-ghost").count(), 1);
  await page.mouse.move(800, 700);
  await page.mouse.click(800, 700);
  assert.equal((await ids()).length, 3);

  // Text fields and open dialogs keep their keys.
  await menu("SelectAll");
  await page.locator("#menuPresetDescription").evaluate((el) => el.click());
  await page.locator(".modal-overlay:not(.hidden)").first().waitFor();
  await page.keyboard.press("Delete");
  await page.evaluate(() => document.activeElement.blur());
  await page.keyboard.press("Delete");
  await page.keyboard.press("ArrowRight");
  assert.equal((await ids()).length, 3);
  assert.deepEqual(await at("widget-100"), [x, y]);
  await page.keyboard.press("Escape");

  // A rejected save tells why.
  rejectSave = true;
  await page.keyboard.press("Control+s");
  await page.waitForFunction(() => !document.getElementById("toast").classList.contains("hidden"));
  assert.equal(await page.locator("#toast").textContent(), "Preset could not be saved: not enough space");
  rejectSave = false;

  // A preset that cannot be loaded: message, and the menu returns to the loaded one.
  await page.locator("#presetSelect").selectOption("Broken");
  await page.waitForFunction(() => document.getElementById("toast").textContent.includes("loaded"));
  assert.equal(await page.locator("#toast").textContent(), "Preset could not be loaded: preset not found");
  assert.equal(await page.locator("#presetSelect").inputValue(), "One");

  // Undo does not reach into the previous preset.
  assert.equal((await enabled("Undo")).Undo, true);
  await page.locator("#presetSelect").selectOption("Two");
  await page.waitForFunction(() => window.__editTest.serializePreset().pages.generator.widgets.some((w) => w.type === "const" && w.params.value === 2));
  await settle();
  assert.deepEqual(await enabled("Undo", "Redo"), { Undo: false, Redo: false });
  await page.keyboard.press("Control+z");
  await settle();
  assert.equal((await widgets()).find((w) => w.id === "widget-100").params.value, 2);

  // Every node type of the Add Node picker has a help page.
  const source = readFileSync(path.join(root, "data/static/js/main.js"), "utf8");
  const start = source.indexOf('{ label: "Midi", types: [');
  const types = [...source.slice(start, source.indexOf("];\n", start) + 2).matchAll(/types: \[([^\]]*)\]/g)]
    .flatMap((match) => [...match[1].matchAll(/"([^"]+)"/g)].map((m) => m[1]));
  assert.ok(types.length > 70);
  for (const type of types) readFileSync(path.join(root, `data/help/widgets/${type}.html`));

  assert.deepEqual(errors, []);
  console.log("PASS Edit menu, shortcuts, history per preset, error messages, help pages");
} finally {
  await browser.close();
}
