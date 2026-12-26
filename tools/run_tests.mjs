// Runs every test of the project and prints one line per test file.
//
//   npm install --prefix tools                 (once; plus `npx --prefix tools playwright install chromium`)
//   node tools/run_tests.mjs                   all tests
//   node tools/run_tests.mjs native            only files whose name contains "native"
//
// Tests are tools/audio_engine_parity/*.test.mjs plus the parity suite run.mjs. "native" tests need a
// C++ compiler (Visual Studio Build Tools on Windows, c++ elsewhere), "ui" tests need Playwright.
import { spawn } from "node:child_process";
import { readdirSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const directory = path.join(path.dirname(fileURLToPath(import.meta.url)), "audio_engine_parity");
const filters = process.argv.slice(2);
const files = readdirSync(directory)
  .filter((name) => name.endsWith(".test.mjs") || name === "run.mjs")
  .filter((name) => filters.length === 0 || filters.some((filter) => name.includes(filter)))
  .sort();
if (files.length === 0) {
  console.error(`No test matches ${filters.join(" ")}`);
  process.exit(2);
}

const TIMEOUT_MS = 300_000;
const failures = [];

function run(name) {
  return new Promise((resolve) => {
    const started = Date.now();
    const child = spawn(process.execPath, [path.join(directory, name)], { stdio: ["ignore", "pipe", "pipe"] });
    let output = "";
    child.stdout.on("data", (chunk) => { output += chunk; });
    child.stderr.on("data", (chunk) => { output += chunk; });
    const timer = setTimeout(() => {
      output += `\nstopped after ${TIMEOUT_MS / 1000} s`;
      child.kill();
    }, TIMEOUT_MS);
    child.on("close", (code) => {
      clearTimeout(timer);
      const ok = code === 0;
      if (!ok) failures.push({ name, output });
      console.log(`${ok ? "PASS" : "FAIL"}  ${name}  (${((Date.now() - started) / 1000).toFixed(1)} s)`);
      resolve();
    });
  });
}

const queue = [...files];
const workers = Math.max(1, Math.min(4, Math.floor(os.cpus().length / 2)));
await Promise.all(Array.from({ length: workers }, async () => {
  while (queue.length > 0) await run(queue.shift());
}));

for (const { name, output } of failures) console.log(`\n---- ${name}\n${output.trim().split("\n").slice(-40).join("\n")}`);
console.log(`\n${files.length - failures.length}/${files.length} test files passed`);
process.exit(failures.length > 0 ? 1 : 0);
