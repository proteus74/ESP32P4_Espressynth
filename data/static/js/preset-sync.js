// Saving presets to the device: one request at a time, the newest state wins, a failed request is
// tried again, and a preset that was changed elsewhere meanwhile is not overwritten silently
// (ETag / If-Match, see POST /api/preset in synth_web_api.hpp). main.js hands in `deps`.

const RETRY_DELAYS_MS = [400, 1200, 3000];

const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// deps: { explain(res) -> Promise<text>, onConflict(name) -> Promise<"mine" | "theirs">, onChange() }
export function createPresetSaver(deps) {
  const queue = [];          // { name, body, reload, layout, force, waiters }
  let inFlight = null;
  let failed = null;         // the entry that gave up, kept for retry()
  let known = { name: null, etag: null }; // stored version the editor's patch is based on
  let lastError = "";
  const ownEtags = [];       // versions this editor wrote; their "presetSaved" may arrive late

  const key = (name) => name || "";

  function url(entry) {
    const query = [entry.name ? `name=${encodeURIComponent(entry.name)}` : "", entry.reload ? "" : "reload=0",
      entry.layout ? "layout=1" : ""].filter(Boolean).join("&");
    return query ? `/api/preset?${query}` : "/api/preset";
  }

  // "saved", "failed" (lastError says why), "theirs" (the other version was chosen) or null (a newer
  // save of the same preset took this one's place).
  async function send(entry) {
    for (let attempt = 0; ; attempt += 1) {
      let retry = false;
      try {
        const headers = { "Content-Type": "application/json" };
        if (!entry.force && known.name === key(entry.name) && known.etag) headers["If-Match"] = known.etag;
        const res = await fetch(url(entry), { method: "POST", headers, body: entry.body });
        if (res.ok) {
          const answer = await res.json().catch(() => null);
          known = { name: key(entry.name), etag: typeof answer?.etag === "string" ? answer.etag : null };
          if (known.etag) ownEtags.push(known.etag);
          if (ownEtags.length > 8) ownEtags.shift();
          return "saved";
        }
        if (res.status === 409) {
          const answer = await res.json().catch(() => null);
          if (answer?.error === "conflict") {
            if (await deps.onConflict(entry.name) !== "mine") return "theirs";
            entry.force = true;
            attempt = -1;
            continue;
          }
        }
        lastError = res.status === 507 ? "the device's storage is full" : await deps.explain(res);
        retry = res.status >= 500 && res.status !== 507;
      } catch (err) {
        lastError = err.message;
        retry = true;
      }
      const newer = queue.find((other) => key(other.name) === key(entry.name));
      if (newer) { // its state is newer anyway
        newer.waiters.unshift(...entry.waiters);
        newer.reload = newer.reload || entry.reload;
        return null;
      }
      if (!retry || attempt >= RETRY_DELAYS_MS.length) return "failed";
      await wait(RETRY_DELAYS_MS[attempt]);
    }
  }

  async function run() {
    if (inFlight) return;
    while (queue.length > 0) {
      inFlight = queue.shift();
      deps.onChange();
      const result = await send(inFlight);
      if (result === "theirs") { // nothing of this patch may be written over the other version
        for (let i = queue.length - 1; i >= 0; i -= 1) {
          if (key(queue[i].name) === key(inFlight.name)) inFlight.waiters.push(...queue.splice(i, 1)[0].waiters);
        }
      }
      failed = result === "failed" ? inFlight : null;
      if (result !== null) inFlight.waiters.forEach((resolve) => resolve(result));
      inFlight = null;
      deps.onChange();
    }
    idleWaiters.splice(0).forEach((resolve) => resolve());
  }
  const idleWaiters = [];

  return {
    // The whole preset as JSON text. Resolves with "saved", "failed" or "theirs".
    save(name, body, { reload = true, layout = false } = {}) {
      return new Promise((resolve) => {
        const last = queue.at(-1);
        if (last && key(last.name) === key(name)) {
          last.body = body;
          last.reload = last.reload || reload;
          last.layout = last.layout || layout;
          last.waiters.push(resolve);
        } else {
          queue.push({ name, body, reload, layout, force: false, waiters: [resolve] });
        }
        failed = null;
        run();
      });
    },
    // The request that gave up goes out again (the connection is back).
    retry() {
      if (!failed || inFlight || queue.length > 0) return;
      queue.push({ ...failed, waiters: [] });
      failed = null;
      run();
    },
    idle: () => (inFlight || queue.length > 0 ? new Promise((resolve) => idleWaiters.push(resolve)) : Promise.resolve()),
    get busy() { return Boolean(inFlight) || queue.length > 0; },
    get failed() { return Boolean(failed); },
    get lastError() { return lastError; },
    get known() { return { ...known }; },
    // A preset was loaded from the device: its version is what later saves are checked against.
    loaded(name, etag) {
      known = { name: key(name), etag: etag || null };
      failed = null;
      deps.onChange();
    },
    // WS "presetSaved": "own" (this editor's save, or one that is still on its way), "foreign" (somebody
    // else wrote the preset this editor shows) or "other" (another preset).
    noteSaved(name, etag) {
      if (key(name) !== known.name) return "other";
      if (inFlight || queue.length > 0 || !etag || etag === known.etag || ownEtags.includes(etag)) return "own";
      return "foreign";
    },
  };
}
