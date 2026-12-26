// Nothing the editor does may cost a patch: a preset that cannot be loaded leaves the open one (and the
// stored one) alone, a save that meets a newer version asks, and a reconnect does not reload over edits.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || "playwright");
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM_PATH || undefined });
const page = await browser.newPage();
const errors = [];
page.on("pageerror", (error) => errors.push(error.message));
const dialogs = [];
page.on("dialog", (dialog) => { dialogs.push(dialog.message()); dialog.accept(); });

await page.addInitScript(() => {
  window.online = true;
  window.sockets = [];
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    constructor() {
      super();
      window.sockets.push(this);
      this.readyState = window.online ? 1 : 0;
      setTimeout(() => (window.online ? this.dispatchEvent(new Event("open")) : this.drop()), window.online ? 0 : 50);
    }
    send() {}
    close() {}
    drop() { this.readyState = 3; this.dispatchEvent(new Event("close")); }
  };
  window.deviceMessage = (data) => window.sockets.at(-1).dispatchEvent(new MessageEvent("message", { data: JSON.stringify(data) }));
});

const widget = (id, type, x) => ({ id, type, label: id, params: {}, ui: { x, y: 60, pageId: "generator" } });
const preset = (...widgets) => ({ schemaVersion: 4, pages: { generator: { widgets, connections: [] }, fx: { widgets: [], connections: [] } } });
const store = new Map([
  ["Good", { etag: '"a1"', data: preset(widget("osc1", "const", 60), widget("probe", "debug", 400)) }],
  ["NoPreset", { etag: '"x1"', data: { hello: "world" } }],
  ["Throws", { etag: '"x2"', data: preset(widget("first", "const", 60), widget("second", "noise", 400)) }],
]);
let current = "Good";
let pageLoads = 0;
let postMode = "ok"; // "ok" | "abort"
const posts = [];    // every POST /api/preset: { name, ifMatch, reload, status }

await page.route("http://safety.test/**", async (route) => {
  const request = route.request();
  const url = new URL(request.url());
  const json = (data, status = 200, headers = {}) => route.fulfill({ status, contentType: "application/json", headers, body: JSON.stringify(data) });
  if (url.pathname === "/api/preset" && request.method() === "POST") {
    const name = url.searchParams.get("name") || "";
    const entry = { name, ifMatch: request.headers()["if-match"] ?? null, reload: url.searchParams.get("reload") !== "0" };
    posts.push(entry);
    if (postMode === "abort") { entry.status = 0; return route.abort(); }
    const stored = store.get(name);
    if (entry.ifMatch && stored && entry.ifMatch !== stored.etag) {
      entry.status = 409;
      return json({ error: "conflict", etag: stored.etag }, 409);
    }
    const etag = `"s${posts.length}"`;
    store.set(name, { etag, data: JSON.parse(request.postData()) });
    entry.status = 200;
    entry.etag = etag;
    return json({ saved: true, etag });
  }
  if (url.pathname === "/api/preset") {
    const name = url.searchParams.get("name") || current;
    const stored = store.get(name);
    return json(stored.data, 200, { "X-Preset-Name": name, ETag: stored.etag });
  }
  if (url.pathname === "/api/preset/select") { current = url.searchParams.get("name") || ""; return json({}); }
  if (url.pathname === "/api/preset/live") return json({ path: `/presets/${current}.json`, entries: [] });
  if (url.pathname === "/api/presets") return json({ presets: [...store.keys()] });
  if (url.pathname === "/api/settings/device") return json({ volume: 1, volumeCc: -1, volumeChannel: -1, paramAutosave: true });
  if (url.pathname.startsWith("/api/")) return json([]);
  try {
    if (url.pathname === "/") pageLoads += 1;
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") body = Buffer.concat([body, Buffer.from(`
const realCreateWidget = createWidget;
createWidget = (...args) => {
  if (args[0] === window.failWidgetType) throw new Error("this widget breaks");
  return realCreateWidget(...args);
};
window.safetyTest = { createWidget, savePresetNow, loadPresetByName, presetSaver, hasUnsavedChanges, markDirty,
  name: () => currentPresetName,
  // Without the link widgets every page gets by itself.
  ids: () => [...document.querySelectorAll(".widget-instance[data-widget-type]")]
    .filter((el) => !el.dataset.widgetType.endsWith("-link")).map((el) => el.id).sort(),
};
`)]);
    return route.fulfill({
      contentType: file.endsWith(".js") ? "text/javascript" : file.endsWith(".css") ? "text/css" : "text/html",
      body,
    });
  } catch {
    return route.fulfill({ status: 404 });
  }
});

const ready = () => page.waitForFunction(() => window.safetyTest && !document.getElementById("audioStartBtn")?.disabled);
const state = () => page.evaluate(() => ({
  ids: window.safetyTest.ids(),
  name: window.safetyTest.name(),
  selected: document.getElementById("presetSelect").value,
  dirty: !document.getElementById("presetDirtyMark").hidden,
  unsaved: window.safetyTest.hasUnsavedChanges(),
  toast: document.getElementById("toast")?.textContent || "",
}));
const storedIds = (name) => Object.values(store.get(name).data.pages).flatMap((p) => p.widgets)
  .filter((w) => !w.type.endsWith("-link")).map((w) => w.id).sort();
const good = { ids: ["osc1", "probe"], name: "Good", selected: "Good", dirty: false, unsaved: false };
const without = ({ toast, ...rest }) => rest;

try {
  await page.goto("http://safety.test/");
  await ready();
  assert.deepEqual(without(await state()), good);

  // 1. What the device sends is no preset: refused before the canvas is touched.
  await page.evaluate(() => window.safetyTest.loadPresetByName("NoPreset"));
  let now = await state();
  assert.deepEqual(without(now), good);
  assert.match(now.toast, /could not be loaded/);
  assert.equal(current, "Good", "the device plays the preset from before again");

  // 2. A preset that breaks halfway through: the patch from before is put back.
  await page.evaluate(() => { window.failWidgetType = "noise"; });
  await page.evaluate(() => window.safetyTest.loadPresetByName("Throws"));
  await page.evaluate(() => { window.failWidgetType = null; });
  now = await state();
  assert.deepEqual(without(now), good);
  assert.match(now.toast, /this widget breaks/);
  assert.equal(current, "Good");

  // 3. A file that is no preset is not imported.
  await page.setInputFiles("#presetImportInput", { name: "broken.json", mimeType: "application/json", buffer: Buffer.from('{"hello":"world"}') });
  await page.waitForFunction(() => /Not imported/.test(document.getElementById("toast")?.textContent || ""));
  assert.deepEqual(without(await state()), good);

  // None of this may have written anything - not at once and not through the autosave either.
  await page.waitForTimeout(2000);
  assert.deepEqual(posts, []);
  assert.deepEqual(storedIds("Good"), ["osc1", "probe"]);
  console.log("PASS failed load: no preset, a preset that breaks while it is built and a broken import leave patch, name and stored preset alone");

  // 4. Somebody else saved this preset; this editor has edits of its own. The save asks.
  const other = preset(widget("theirs", "const", 60));
  store.set("Good", { etag: '"b2"', data: other });
  const mine = page.evaluate(() => { const t = window.safetyTest; t.createWidget("const", "Mine", 60, 300); return t.savePresetNow(); });
  await page.waitForSelector("#presetConflictOverlay:not(.hidden)");
  assert.equal((await state()).dirty, true);
  await page.click("#presetConflictMine");
  await mine;
  // createWidget() saves by itself, so two saves were asked for; the second one carries the same patch.
  assert.deepEqual(posts.map(({ ifMatch, status }) => ({ ifMatch, status })),
    [{ ifMatch: '"a1"', status: 409 }, { ifMatch: null, status: 200 }, { ifMatch: '"s2"', status: 200 }]);
  now = await state();
  assert.equal(now.ids.length, 3);
  assert.equal(now.dirty, false);
  assert.equal(storedIds("Good").length, 3);
  assert.equal(await page.locator("#presetConflictOverlay.hidden").count(), 1);

  // The next save is checked against the version this editor wrote itself.
  await page.evaluate(() => { const t = window.safetyTest; t.createWidget("const", "More", 60, 500); return t.savePresetNow(); });
  assert.deepEqual(posts.slice(3).map(({ ifMatch, status }) => ({ ifMatch, status })),
    [{ ifMatch: '"s3"', status: 200 }, { ifMatch: '"s4"', status: 200 }]);

  // Again a foreign version, this time it is the one to keep.
  store.set("Good", { etag: '"c3"', data: other });
  const before = posts.length;
  const theirs = page.evaluate(() => { const t = window.safetyTest; t.createWidget("const", "Lost", 60, 700); return t.savePresetNow(); });
  await page.waitForSelector("#presetConflictOverlay:not(.hidden)");
  await page.click("#presetConflictTheirs");
  await theirs;
  await page.waitForFunction(() => window.safetyTest.ids().join() === "theirs");
  await page.waitForFunction(() => !window.safetyTest.hasUnsavedChanges());
  assert.equal(posts.length, before + 1, "only the refused request, nothing was written over the other version");
  assert.deepEqual(store.get("Good").data, other);
  console.log("PASS 409: If-Match with the loaded version, overwrite with mine, load the other version");

  // 5. "presetSaved" from another editor: followed when there is nothing unsaved, announced otherwise.
  store.set("Good", { etag: '"d4"', data: preset(widget("remote", "const", 60), widget("probe", "debug", 400)) });
  await page.evaluate(() => window.deviceMessage({ type: "presetSaved", name: "Good", etag: '"d4"' }));
  await page.waitForFunction(() => window.safetyTest.ids().join() === "probe,remote");
  await page.waitForFunction(() => !window.safetyTest.hasUnsavedChanges());
  await page.evaluate(() => {
    document.getElementById("paramAutosaveBtn").click(); // off: a changed value stays unsaved
  });
  await page.waitForTimeout(300);
  store.set("Good", { etag: '"e5"', data: other });
  await page.evaluate(() => {
    window.safetyTest.markDirty();
    window.deviceMessage({ type: "presetSaved", name: "Good", etag: '"e5"' });
  });
  await page.waitForTimeout(300);
  now = await state();
  assert.deepEqual(now.ids, ["probe", "remote"], "the editor keeps its own patch");
  assert.equal(now.dirty, true);
  assert.match(now.toast, /changed somewhere else/);
  console.log("PASS presetSaved: a clean editor follows, one with edits keeps them and says so");

  // 6. The connection drops for a while and comes back: no reload over unsaved changes.
  assert.equal((await state()).unsaved, true);
  assert.equal(pageLoads, 1);
  await page.evaluate(() => { window.online = false; window.sockets.at(-1).drop(); });
  await page.waitForSelector("#connectionLostOverlay:not(.hidden)", { timeout: 15000 });
  await page.evaluate(() => { window.online = true; });
  await page.waitForSelector("#reconnectNotice:not([hidden])", { timeout: 15000 });
  assert.equal(pageLoads, 1, "the page was not reloaded");
  assert.equal(await page.locator("#connectionLostOverlay.hidden").count(), 1);
  assert.deepEqual((await state()).ids, ["probe", "remote"]);
  store.set("Good", { etag: '"s0"', data: store.get("Good").data }); // no conflict here, that is tested above
  await page.evaluate(() => window.safetyTest.presetSaver.loaded("Good", '"s0"'));
  await page.click("#reconnectSave");
  await page.waitForSelector("#reconnectNotice", { state: "hidden" });
  assert.equal(posts.at(-1).status, 200);
  assert.equal(posts.at(-1).reload, true, "a full save: the device rebuilds its graph from the editor's patch");
  assert.deepEqual(storedIds("Good"), ["probe", "remote"]);
  assert.equal((await state()).unsaved, false);

  // A save that cannot get through keeps the patch marked as unsaved and goes out again later.
  postMode = "abort";
  const failing = page.evaluate(() => { const t = window.safetyTest; t.createWidget("const", "Offline", 60, 500); return t.savePresetNow(); });
  await page.waitForFunction(() => document.getElementById("presetDirtyMark").classList.contains("saving"));
  await failing;
  now = await state();
  assert.equal(now.unsaved, true);
  assert.equal(await page.locator("#presetDirtyMark.failed").count(), 1);
  assert.ok(posts.filter((p) => p.status === 0).length >= 2, "the request was tried again");
  postMode = "ok";
  await page.evaluate(() => window.safetyTest.savePresetNow());
  assert.equal((await state()).unsaved, false);
  assert.equal(storedIds("Good").length, 3);

  // Without unsaved changes the page reloads as before and shows what the device has.
  await page.evaluate(() => { window.online = false; window.sockets.at(-1).drop(); });
  await page.waitForSelector("#connectionLostOverlay:not(.hidden)", { timeout: 15000 });
  const reloaded = page.waitForEvent("load", { timeout: 15000 });
  await page.evaluate(() => { window.online = true; });
  await reloaded;
  await ready();
  assert.equal(pageLoads, 2);
  assert.equal((await state()).ids.length, 3);
  assert.deepEqual(dialogs, [], "no \"leave the page?\" question for a reload without unsaved changes");
  console.log("PASS reconnect: unsaved changes keep the page and offer save or discard, a failed save is kept and retried, a clean editor reloads");

  assert.deepEqual(errors, []);
} finally {
  await browser.close();
}
