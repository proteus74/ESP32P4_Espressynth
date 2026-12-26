// The preset selection follows presets saved, renamed or deleted on the device.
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
await page.addInitScript(() => {
  window.sockets = [];
  window.WebSocket = class extends EventTarget {
    static OPEN = 1;
    readyState = 1;
    constructor() { super(); window.sockets.push(this); }
    send() {}
    close() {}
  };
  window.deviceMessage = (data) => {
    for (const socket of window.sockets) {
      const event = new MessageEvent("message", { data: JSON.stringify(data) });
      socket.dispatchEvent(event);
      socket.onmessage?.(event);
    }
  };
});
let presets = ["Bass", "Moog"];
await page.route("http://presets.test/**", async (route) => {
  const url = new URL(route.request().url());
  if (url.pathname.startsWith("/api/")) {
    const data = url.pathname === "/api/preset" ? { schemaVersion: 4, widgets: [], connections: [] }
      : url.pathname === "/api/presets" ? { presets } : [];
    return route.fulfill({ contentType: "application/json", body: JSON.stringify(data) });
  }
  try {
    const file = path.join(root, "data", url.pathname === "/" ? "index.html" : url.pathname);
    return route.fulfill({
      contentType: file.endsWith(".js") ? "text/javascript" : file.endsWith(".css") ? "text/css" : "text/html",
      body: readFileSync(file),
    });
  } catch {
    return route.fulfill({ status: 404 });
  }
});

const listed = (names) => page.waitForFunction((want) =>
  JSON.stringify([...document.getElementById("presetSelect").options].map((o) => o.value)) === want,
JSON.stringify(["", ...names]), { timeout: 10000 });
try {
  await page.goto("http://presets.test/");
  await listed(presets);
  // Saved under a new name on the device; more names than the old 1 KB answer could hold.
  presets = ["Bass", ...Array.from({ length: 300 }, (_, i) => `Copy ${1000 + i}`), "Moog"];
  await page.evaluate(() => window.deviceMessage({ type: "presetListChanged" }));
  await listed(presets);
  presets = ["Moog"];
  await page.evaluate(() => window.deviceMessage({ type: "presetListChanged" }));
  await listed(presets);
  assert.deepEqual(errors, []);
  console.log("PASS preset selection follows changes on the device");
} finally {
  await browser.close();
}
