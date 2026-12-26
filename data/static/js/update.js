// Settings > Update: installs an update file from tools/deploy.py (file format and device side:
// main/features/update/update_manager.hpp). The file comes from this computer or, only on a
// click, from jolabi.de. The device writes it into its second slot and restarts; if the new
// version does not start properly it goes back to the old one, which is reported here too.

import { authState, explainRefusal } from "./access.js?v=1";

const RELEASES = "https://jolabi.de/static/firmware/espressynth/";
const MAGIC = "ESYNUPD1";
const RESTART_TIMEOUT_MS = 240000; // includes writing the Wi-Fi chip's firmware
const RESULT_KEY = "espressynthUpdateResult";

const $ = (id) => document.getElementById(id);
let info = null;       // GET /api/update
let release = null;    // matching entry of updates.json
let host = null;       // { saveBeforeRestart, showToast, reload } from main.js

async function fetchInfo(timeoutMs = 5000) {
  const res = await fetch("/api/update", { cache: "no-store", signal: AbortSignal.timeout(timeoutMs) });
  if (!res.ok) throw new Error(`HTTP ${res.status}`);
  return res.json();
}

function setHint(text, isError = false) {
  const hint = $("updateHint");
  hint.textContent = text;
  hint.hidden = !text;
  hint.classList.toggle("modal-hint-error", isError);
}

// Called whenever the settings open. The section stays hidden with a firmware that has no updates.
export async function refreshUpdateSettings() {
  release = null;
  $("updateInstallRelease").hidden = true;
  try {
    info = await fetchInfo();
  } catch {
    info = null;
  }
  $("settingsUpdateSection").hidden = !info;
  if (!info) return;
  $("updateVersion").textContent = `Version ${info.version} (${info.gitVersion})`;
  $("updatePrevious").hidden = !info.previous;
  $("updatePrevious").textContent = `Back to ${info.previous}…`;
  setHint(info.otherFailed ? "The last update did not start properly, so the device went back to this version." : "", info.otherFailed);
}

async function readHeader(file) {
  const start = new DataView(await file.slice(0, 12).arrayBuffer());
  const magic = start.byteLength === 12 ? String.fromCharCode(...new Uint8Array(start.buffer, 0, 8)) : "";
  if (magic !== MAGIC) throw new Error("This is not an Espressynth update file.");
  const length = start.getUint32(8, true);
  const header = JSON.parse(await file.slice(12, 12 + length).text());
  const size = header.parts.reduce((sum, part) => sum + part.size, 12 + length);
  if (size !== file.size) throw new Error("The update file is incomplete.");
  if (header.board !== info.board) throw new Error(`This update is for another board (${header.board}, this device: ${info.board}).`);
  if (header.chip !== info.chip) throw new Error(`This update is for ESP32-P4 ${header.chip}.x, this device has ${info.chip}.x.`);
  return header;
}

function showProgress(text, percent = null) {
  $("updateOverlay").classList.remove("hidden");
  $("updateProgressText").textContent = text;
  if (percent === null) $("updateProgressBar").removeAttribute("value");
  else $("updateProgressBar").value = percent;
}

// While true, the lost connection is expected and handled here (main.js would reload the page).
export function isUpdating() {
  return !$("updateOverlay").classList.contains("hidden");
}

function hideProgress() {
  $("updateOverlay").classList.add("hidden");
}

function upload(file) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    xhr.open("POST", "/api/update");
    xhr.upload.onprogress = (e) => {
      const percent = Math.min(99, Math.floor((e.loaded / e.total) * 100));
      showProgress(`Writing the update: ${percent} %`, percent);
    };
    xhr.onload = () => {
      if (xhr.status === 200) return resolve();
      let message = `HTTP ${xhr.status}`;
      try { message = JSON.parse(xhr.responseText).error || message; } catch { /* no JSON body */ }
      reject(new Error(explainRefusal(message) || message));
    };
    xhr.onerror = () => reject(new Error("the connection was interrupted"));
    xhr.send(file);
  });
}

// Waits until the device is back, then reloads the page: it belongs to the version that runs now.
async function waitForRestart(oldSlot, version) {
  showProgress("The device restarts with the new version…");
  const started = Date.now();
  let wasAway = false;
  while (Date.now() - started < RESTART_TIMEOUT_MS) {
    await new Promise((resolve) => setTimeout(resolve, 1500));
    let now;
    try {
      now = await fetchInfo(3000);
    } catch {
      wasAway = true;
      continue;
    }
    if (now.starting) continue; // the new version runs, but has not proven itself yet
    if (now.slot !== oldSlot) {
      finish(`Version ${now.version} is running.`);
      return;
    }
    if (wasAway) { // the old slot again
      finish(`Version ${version} did not start properly. The device went back to version ${now.version}.`);
      return;
    }
  }
  showProgress("The device does not answer. Wait for its display, then reload this page; it may have a new address.", 0);
}

function finish(message) {
  sessionStorage.setItem(RESULT_KEY, message);
  host.reload();
}

async function install(file) {
  let sent = false;
  try {
    const header = await readHeader(file);
    // An unsigned file is only accepted from somebody who is logged in with the device's password.
    // Asked before the upload, which would take a minute only to be refused. null: older firmware.
    const auth = header.sig ? null : await authState();
    if (auth && !(auth.required && auth.loggedIn)) throw new Error(explainRefusal("signature"));
    const unsigned = auth ? "\n\nThis file is not signed. Only install it if you know where it comes from." : "";
    const wifiChip = header.hosted !== info.hosted
      ? "\n\nThis update also renews the firmware of the Wi-Fi chip. That takes about a minute longer, and going back " +
        "to the previous version may need a USB cable afterwards."
      : "";
    if (!confirm(`Install version ${header.version}? Running now: ${info.version}.\n\nThe sound stops and the device ` +
                 `restarts on its own. Do not switch it off meanwhile.${wifiChip}${unsigned}`)) return;
    const oldSlot = info.slot;
    await host.saveBeforeRestart();
    showProgress("Writing the update: 0 %", 0);
    sent = true;
    await upload(file);
    await waitForRestart(oldSlot, header.version);
  } catch (err) {
    if (sent) return finish(`Not updated: ${err.message}. Version ${info.version} stays.`); // the page may have lost its connection
    hideProgress();
    setHint(`Not updated: ${err.message}`, true);
  }
}

async function checkReleases() {
  const button = $("updateCheck");
  button.disabled = true;
  release = null;
  $("updateInstallRelease").hidden = true;
  setHint("Asking jolabi.de…");
  try {
    const res = await fetch(`${RELEASES}updates.json`, { cache: "no-store" });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const found = (await res.json()).find((entry) => entry.board === info.board && entry.chip === info.chip);
    if (!found) {
      setHint("There is no version for this board on jolabi.de.");
    } else if (Number(found.version) > Number(info.version)) {
      release = found;
      $("updateInstallRelease").textContent = `Install ${found.version}…`;
      $("updateInstallRelease").hidden = false;
      setHint(`Version ${found.version} is available.`);
    } else {
      setHint(`No newer version, jolabi.de has ${found.version}.`);
    }
  } catch (err) {
    setHint(`jolabi.de could not be asked: ${err.message}`, true);
  } finally {
    button.disabled = false;
  }
}

async function installRelease() {
  let file;
  try {
    showProgress("Downloading from jolabi.de…");
    const res = await fetch(RELEASES + release.file);
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    file = await res.blob();
  } catch (err) {
    setHint(`The download failed: ${err.message}`, true);
    return;
  } finally {
    hideProgress();
  }
  await install(file);
}

async function backToPrevious() {
  if (!confirm(`Go back to version ${info.previous}? The sound stops and the device restarts.`)) return;
  try {
    const { slot, previous } = info;
    await host.saveBeforeRestart();
    const res = await fetch("/api/update/previous", { method: "POST" });
    if (!res.ok) {
      const code = await res.json().then((answer) => answer.error, () => "");
      throw new Error(explainRefusal(code) || code || `HTTP ${res.status}`);
    }
    await waitForRestart(slot, previous);
  } catch (err) {
    hideProgress();
    setHint(`Not changed: ${err.message}`, true);
  }
}

export function initUpdate(hooks) {
  host = hooks;
  const input = $("updateFileInput");
  $("updateChooseFile").addEventListener("click", () => {
    input.value = "";
    input.click();
  });
  input.addEventListener("change", () => { if (input.files[0]) install(input.files[0]); });
  $("updateCheck").addEventListener("click", checkReleases);
  $("updateInstallRelease").addEventListener("click", installRelease);
  $("updatePrevious").addEventListener("click", backToPrevious);

  const result = sessionStorage.getItem(RESULT_KEY);
  if (result) {
    sessionStorage.removeItem(RESULT_KEY);
    host.showToast(result, 10000);
  }
}
