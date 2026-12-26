// Access to the device (main/features/web/guard.hpp): the optional password with its login dialog,
// Settings > Access, and plain words for a request the device refuses. fetch() is wrapped so that
// every module gets the login without knowing of it. Older firmware has none of this (404).

const REFUSALS = {
  login: "You are not logged in.",
  host: "The device does not accept the address in the address bar. Open it by its IP address or by its own name, for example http://espressynth.local.",
  origin: "The device refused this request because it did not come from its own page.",
  hotspot: "Not possible over the device's open hotspot. Connect the device to your Wi-Fi first, or give the hotspot a password.",
  signature: "This update file is not signed with the key this firmware trusts. To install it anyway, set a password under Settings > Access and log in.",
};

// "" for an error code that needs no translation.
export const explainRefusal = (code) => REFUSALS[code] || "";

const $ = (id) => document.getElementById(id);
const plainFetch = window.fetch.bind(window);
let deps = null;     // { showToast, onLogin } from main.js
let login = null;    // the login in progress, shared by every request that waits for it
let lastRefusal = "";
let checking = null; // one question to /api/auth at a time, the device may be gone

// null: the device has no access control (older firmware, or no device at all).
export async function authState() {
  try {
    const res = await plainFetch("/api/auth", { cache: "no-store", signal: AbortSignal.timeout(4000) });
    const state = res.ok ? await res.json() : null;
    return typeof state?.required === "boolean" ? state : null;
  } catch {
    return null;
  }
}

function post(path, body) {
  return plainFetch(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
}

// Resolves once the user is logged in.
function askLogin() {
  if (login) return login;
  login = new Promise((resolve) => {
    $("loginOverlay").classList.remove("hidden");
    $("loginError").hidden = true;
    $("loginPassword").value = "";
    $("loginPassword").focus();
    $("loginForm").onsubmit = async (event) => {
      event.preventDefault();
      $("loginSubmit").disabled = true;
      let message = "";
      try {
        const res = await post("/api/auth/login", { password: $("loginPassword").value });
        if (res.status === 429) message = "Too many wrong attempts. Wait a moment, then try again.";
        else if (!res.ok) message = "That is not the password.";
      } catch {
        message = "The device does not answer.";
      }
      $("loginSubmit").disabled = false;
      if (message) {
        $("loginError").textContent = message;
        $("loginError").hidden = false;
        $("loginPassword").select();
        return;
      }
      $("loginPassword").value = "";
      $("loginOverlay").classList.add("hidden");
      login = null;
      resolve();
      deps.onLogin();
    };
  });
  return login;
}

// For a connection the device closed before it began: with a password set, /ws needs the login too.
// Resolves true once a login that was missing is done, false when none is needed.
export async function loginIfNeeded() {
  if (login) return login.then(() => true);
  if (checking) return false; // that one shows the dialog if it is needed
  checking = authState().finally(() => { checking = null; });
  const state = await checking;
  if (!state?.required || state.loggedIn) return false;
  await askLogin();
  return true;
}

async function guardedFetch(input, init) {
  const res = await plainFetch(input, init);
  if (res.status !== 401 && res.status !== 403) return res;
  const url = new URL(typeof input === "string" ? input : input.url, window.location.href);
  if (url.origin !== window.location.origin || !url.pathname.startsWith("/api/") || url.pathname.startsWith("/api/auth")) return res;
  let code = null;
  try {
    code = (await res.clone().json()).error;
  } catch {
    // not one of the guard's answers
  }
  if (res.status === 401 && code === "login") {
    await askLogin();
    return plainFetch(input, init); // the same request again, now with the session cookie
  }
  if (res.status === 403 && REFUSALS[code] && code !== lastRefusal) {
    // Said once in a row: a page full of requests would otherwise repeat it for each of them.
    lastRefusal = code;
    setTimeout(() => { lastRefusal = ""; }, 5000);
    deps.showToast(REFUSALS[code], 10000);
  }
  return res;
}

function setHint(text, isError = false) {
  const hint = $("accessHint");
  hint.textContent = text;
  hint.hidden = !text;
  hint.classList.toggle("modal-hint-error", isError);
}

// Called whenever the settings open.
export async function refreshAccessSettings() {
  const state = await authState();
  $("settingsAccessSection").hidden = !state;
  if (!state) return;
  $("accessStatus").textContent = state.required ? "A password is set." : "No password: everybody in your network can use and change the device.";
  $("accessCurrentRow").hidden = !state.required;
  $("accessSet").textContent = state.required ? "Change password" : "Set password";
  $("accessRemove").hidden = !state.required;
  $("accessLogout").hidden = !state.required;
  for (const id of ["accessCurrent", "accessNew", "accessRepeat"]) $(id).value = "";
  setHint(state.hotspot ? REFUSALS.hotspot : "");
}

// newPassword "" removes the password.
async function changePassword(newPassword) {
  let res;
  try {
    res = await post("/api/auth/password", { current: $("accessCurrent").value, new: newPassword });
  } catch {
    return setHint("The device does not answer.", true);
  }
  if (!res.ok) {
    const code = await res.json().then((answer) => answer.error, () => null);
    return setHint(res.status === 401 ? "The current password is wrong."
      : res.status === 400 ? "The new password needs 8 to 64 characters."
      : explainRefusal(code) || `Not changed (HTTP ${res.status}).`, true);
  }
  // A new password ends every session; this browser stays in.
  if (newPassword && (await authState())?.loggedIn === false) await post("/api/auth/login", { password: newPassword }).catch(() => {});
  await refreshAccessSettings();
  setHint(newPassword ? "The password is set. Other browsers have to log in again." : "The password is removed.");
}

export function initAccess(hooks) {
  deps = hooks;
  window.fetch = guardedFetch;
  $("accessSet").addEventListener("click", () => {
    const password = $("accessNew").value;
    if (password.length < 8 || password.length > 64) return setHint("The new password needs 8 to 64 characters.", true);
    if (password !== $("accessRepeat").value) return setHint("The two new passwords differ.", true);
    changePassword(password);
  });
  $("accessRemove").addEventListener("click", () => {
    if (confirm("Remove the password? Everybody in your network can then use and change the device.")) changePassword("");
  });
  $("accessLogout").addEventListener("click", async () => {
    await post("/api/auth/logout", {}).catch(() => {});
    hooks.onLogout();
    askLogin();
  });
}
