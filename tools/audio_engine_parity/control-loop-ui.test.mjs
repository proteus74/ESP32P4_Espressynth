// Control cables may form a loop (feedback). The editor passes the value round with one tick of delay
// instead of calling itself without end, a loop that settles comes to rest, and one that counts keeps counting.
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
    send(value) { (window.sent ||= []).push(JSON.parse(value)); }
    close() {}
  };
});
await page.route("http://loop.test/**", async (route) => {
  const url = new URL(route.request().url());
  if (url.pathname.startsWith("/api/")) {
    const data = url.pathname === "/api/preset" ? { schemaVersion: 4, widgets: [], connections: [] }
      : url.pathname === "/api/presets" ? { presets: [] } : [];
    return route.fulfill({ contentType: "application/json", body: JSON.stringify(data) });
  }
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    let body = readFileSync(file);
    if (url.pathname === "/static/js/main.js") body = Buffer.concat([body, Buffer.from(`
window.loopTest = { createWidget, serializePreset, applyPresetData, deliverToWidget,
  setConst(id, value) { applyWidgetParams("const", id, { value }); refreshControlGraph(); },
  wire(from, to, toPort) {
    connections.push({ id: "loop-" + connections.length, from: { widgetId: from, portId: "value" }, to: { widgetId: to, portId: toPort } });
    refreshControlGraph();
  },
  unwire(to, toPort) {
    connections = connections.filter((c) => c.to.widgetId !== to || c.to.portId !== toPort);
    refreshControlGraph();
  },
  idle: () => loopTimer === null,
  read: (id, role) => Number(document.getElementById(id).querySelector('[data-role="' + role + '-readout"]').textContent),
};
`)]);
    return route.fulfill({ contentType: file.endsWith(".js") ? "text/javascript" : file.endsWith(".css") ? "text/css" : "text/html", body });
  } catch {
    return route.fulfill({ status: 404 });
  }
});

try {
  await page.goto("http://loop.test/");
  await page.waitForFunction(() => window.loopTest && !document.getElementById("audioStartBtn")?.disabled);

  // adder = 2 + multiplier, multiplier = adder * 0.5: settles at 4.
  const ids = await page.evaluate(() => {
    const t = window.loopTest;
    const ids = {
      two: t.createWidget("const", "Two", 40, 40).id,
      half: t.createWidget("const", "Half", 40, 300).id,
      adder: t.createWidget("adder", "Adder", 300, 40).id,
      multiplier: t.createWidget("multiplier", "Multiplier", 600, 40).id,
    };
    t.setConst(ids.two, 2);
    t.setConst(ids.half, 0.5);
    t.wire(ids.two, ids.adder, "in1");
    t.wire(ids.half, ids.multiplier, "in2");
    t.wire(ids.adder, ids.multiplier, "in1");
    t.wire(ids.multiplier, ids.adder, "in2"); // closes the loop
    return ids;
  });
  const read = () => page.evaluate((ids) => ({
    adder: window.loopTest.read(ids.adder, "adder"),
    multiplier: window.loopTest.read(ids.multiplier, "multiplier"),
    idle: window.loopTest.idle(),
  }), ids);
  const first = await read();
  assert.ok(first.adder < 4, `one step per tick, not the whole way at once (adder shows ${first.adder})`);
  await page.waitForFunction((ids) => window.loopTest.read(ids.adder, "adder") === 4 && window.loopTest.idle(), ids);
  await page.waitForTimeout(100);
  assert.deepEqual(await read(), { adder: 4, multiplier: 2, idle: true }, "a settled loop is quiet");

  // A new value from outside travels round the loop again.
  await page.evaluate((ids) => window.loopTest.setConst(ids.two, 3), ids);
  await page.waitForFunction((ids) => window.loopTest.read(ids.adder, "adder") === 6 && window.loopTest.idle(), ids);
  assert.deepEqual(await read(), { adder: 6, multiplier: 3, idle: true });

  // Saved and loaded again, the nodes inside the loop are set up as well.
  await page.evaluate(async () => { const t = window.loopTest; await t.applyPresetData(t.serializePreset()); });
  await page.waitForFunction((ids) => window.loopTest.read(ids.adder, "adder") === 6 && window.loopTest.idle(), ids);
  assert.deepEqual(await read(), { adder: 6, multiplier: 3, idle: true });

  // Without the feedback cable the adder is back at its one input.
  await page.evaluate((ids) => window.loopTest.unwire(ids.adder, "in2"), ids);
  await page.waitForTimeout(100);
  assert.deepEqual(await read(), { adder: 3, multiplier: 1.5, idle: true });
  console.log("PASS control loop: settles one tick at a time, follows a new value, survives save and load, ends with the cable");

  // adder = 1 + adder: never settles, counts up tick by tick and leaves the page responsive.
  const counter = await page.evaluate((ids) => {
    const t = window.loopTest;
    const id = t.createWidget("adder", "Counter", 300, 400).id;
    t.setConst(ids.two, 1);
    t.wire(ids.two, id, "in1");
    t.wire(id, id, "in2");
    return id;
  }, ids);
  const at = () => page.evaluate((id) => window.loopTest.read(id, "adder"), counter);
  const early = await at();
  await page.waitForTimeout(500);
  const later = await at();
  assert.ok(later > early + 5 && later < early + 200, `counts at tick rate (${early} -> ${later})`);
  await page.evaluate((id) => window.loopTest.unwire(id, "in2"), counter);
  await page.waitForTimeout(100);
  assert.equal(await at(), 1);
  assert.equal((await read()).idle, true);
  console.log("PASS control loop: a loop that never settles runs at tick rate and stops with its cable");

  // Values that only follow a cable are not sent to the device and are no edits.
  const sent = await page.evaluate(() => (window.sent || []).filter((m) => m.type === "paramUpdate" && !m.widgetId.startsWith("@")));
  assert.deepEqual(sent, []);
  assert.deepEqual(errors, []);
} finally {
  await browser.close();
}
