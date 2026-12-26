// Settings > Hardware > Controls: rotary encoders, push buttons and pots wired to the device ("Panel 1".."Panel 16",
// main/features/panel). Changes take effect at once. What an element moves in a patch is learned at the control itself.

const $ = (id) => document.getElementById(id);
const MAX = 16;
const TYPES = { encoder: "Rotary encoder", button: "Button", pot: "Pot on a pin", ads: "Pot on an ADS1115" };
const TURN = [["auto", "Open page"], ["none", "Only learned"], ["tempo", "Master Tempo"], ["volume", "Master Volume"],
  ["preset", "Change preset"], ["page", "Change page"]];
const PRESS = [["auto", "Open page"], ["none", "Only learned"], ["prevPreset", "Previous preset"], ["nextPreset", "Next preset"],
  ["prevPage", "Previous page"], ["nextPage", "Next page"], ["playStop", "Play / Stop"], ["panic", "Panic"]];
const BOOT_PINS = [35, 36, 37, 38]; // read at power-up, a low level there can select another boot mode
const isPot = (element) => element.type === "pot" || element.type === "ads";

function make(tag, props = {}, ...children) {
  const node = Object.assign(document.createElement(tag), props);
  node.append(...children);
  return node;
}

// deps: { showToast(text), onChange() }
export function createPanelControls(deps) {
  let info = null;      // last GET, null = firmware without this endpoint
  let elements = [];    // as edited; an element without all of its pins is not sent yet
  let automatic = true;
  let calibration = null; // { n, left } while "Calibrate" waits for the second end
  const opened = new Set();

  const summary = () => {
    $("panelSummaryText").textContent = elements.length ? elements.map((e) => e.name || `Panel ${e.n}`).join(", ") : "Nothing connected";
  };

  async function load() {
    try {
      const res = await fetch("/api/settings/controls");
      const body = res.ok ? await res.json() : null;
      info = Array.isArray(body?.elements) ? body : null;
    } catch {
      info = null;
    }
    $("settingsPanelSection").hidden = !info;
    if (!info) return;
    const before = JSON.stringify([automatic, elements]);
    const unfinished = elements.filter((e) => !complete(e) && !info.elements.some((other) => other.n === e.n));
    elements = [...info.elements, ...unfinished].sort((a, b) => a.n - b.n);
    automatic = info.auto !== false;
    summary();
    deps.onChange();
    // The device announces every change, also the ones made here: nothing new to draw then.
    if (JSON.stringify([automatic, elements]) !== before || !$("panelElementList").hasChildNodes()) render();
  }

  function complete(e) {
    if (e.type === "encoder") return e.a >= 0 && e.b >= 0;
    if (e.type === "button") return e.button >= 0;
    return e.type !== "pot" || e.a >= 0;
  }

  // Sends the whole setup. The device answers with the reason when it cannot take it.
  async function send() {
    const error = $("panelError");
    try {
      const res = await fetch("/api/settings/controls", {
        method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ auto: automatic, elements: elements.filter(complete) }),
      });
      if (!res.ok) throw new Error((await res.json().catch(() => ({}))).error || `HTTP ${res.status}`);
      error.hidden = true;
      summary();
      deps.onChange();
      return true;
    } catch (err) {
      error.textContent = `Not taken over: ${err.message}`;
      error.hidden = false;
      return false;
    }
  }

  // Pin -> who uses it, without the pins of `self`.
  function owners(self) {
    const map = new Map(info.pins.filter((p) => p.owner).map((p) => [p.pin, p.owner]));
    for (const e of elements) {
      if (e === self) continue;
      for (const pin of [e.a, e.b, e.button]) if (pin >= 0) map.set(pin, `Panel ${e.n}`);
    }
    return map;
  }

  function field(label, control) {
    return make("label", { className: "modal-field" }, make("span", { textContent: label }), control);
  }

  function select(options, value, onChange) {
    const node = make("select");
    for (const [optionValue, text, disabled] of options) {
      node.append(make("option", { value: String(optionValue), textContent: text, disabled: disabled === true }));
    }
    node.value = String(value);
    node.addEventListener("change", () => onChange(node.value));
    return node;
  }

  function checkbox(text, checked, onChange) {
    const box = make("input", { type: "checkbox", checked });
    box.addEventListener("change", () => onChange(box.checked));
    return make("label", { className: "modal-field modal-field-checkbox" }, box, make("span", { textContent: text }));
  }

  function pinField(e, key, label, { optional = false, analog = false } = {}) {
    const used = owners(e);
    for (const other of ["a", "b", "button"]) if (other !== key && e[other] >= 0) used.set(e[other], "this element");
    const options = [[-1, optional ? "Not connected" : "Select…"]];
    for (const p of info.pins) {
      if (analog && !p.analog) continue;
      const owner = used.get(p.pin);
      options.push([p.pin, `GPIO${p.pin}${owner ? ` – ${owner}` : BOOT_PINS.includes(p.pin) ? " (boot pin)" : p.analog && !analog ? " (analog)" : ""}`, Boolean(owner)]);
    }
    return field(label, select(options, e[key] ?? -1, (value) => change(e, { [key]: Number(value) })));
  }

  async function change(e, values) {
    const before = { ...e };
    Object.assign(e, values);
    if (complete(e) && !(await send())) {
      for (const key of Object.keys(values)) e[key] = before[key]; // the device keeps the old one
    }
    render();
  }

  async function readPot(n) {
    const res = await fetch("/api/settings/controls");
    const reading = (await res.json()).readings?.[n];
    if (!(reading >= 0)) throw new Error("the device cannot read this pot");
    return reading;
  }

  async function calibrate(e) {
    try {
      const reading = await readPot(e.n);
      if (calibration?.n !== e.n || calibration.left === undefined) {
        calibration = { n: e.n, left: calibration?.n === e.n ? reading : undefined };
        render();
        return;
      }
      const { left } = calibration;
      calibration = null;
      if (Math.abs(reading - left) <= 0.05) {
        deps.showToast("The pot hardly moved. Check its wiring and calibrate again.");
        render();
        return;
      }
      await change(e, { low: Math.min(left, reading), high: Math.max(left, reading), invert: left > reading });
    } catch (err) {
      calibration = null;
      deps.showToast(`Calibration failed: ${err.message}`);
      render();
    }
  }

  function calibrationRow(e) {
    const active = calibration?.n === e.n;
    const text = !active ? "" : calibration.left === undefined ? "Turn the pot fully left, then press Next." : "Turn it fully right, then press Done.";
    const button = make("button", {
      type: "button", className: "btn-secondary", disabled: !complete(e),
      textContent: !active ? "Calibrate" : calibration.left === undefined ? "Next" : "Done",
    });
    button.addEventListener("click", () => calibrate(e));
    return make("div", { className: "panel-calibrate" }, button, make("span", { className: "modal-field-hint", textContent: text }));
  }

  function describe(e) {
    const pin = (value) => (value >= 0 ? `GPIO${value}` : "?");
    if (e.type === "encoder") return `${pin(e.a)}, ${pin(e.b)}${e.button >= 0 ? `, button ${pin(e.button)}` : ""}`;
    if (e.type === "button") return pin(e.button);
    if (e.type === "pot") return pin(e.a);
    return `0x${e.address.toString(16).toUpperCase()}, A${e.channel}`;
  }

  function body(e) {
    const grid = make("div", { className: "addon-pin-grid" });
    const name = make("input", { type: "text", maxLength: 23, value: e.name || "", placeholder: `Panel ${e.n}` });
    name.addEventListener("change", () => change(e, { name: name.value.trim() }));
    grid.append(field("Name", name));
    if (e.type === "encoder") {
      grid.append(pinField(e, "a", "Pin A (CLK)"), pinField(e, "b", "Pin B (DT)"), pinField(e, "button", "Button (SW)", { optional: true }),
        field("Pulses per detent", select([[4, "4 (EC11, KY-040)"], [2, "2"], [1, "1"]], e.pulses, (v) => change(e, { pulses: Number(v) }))));
    } else if (e.type === "button") {
      grid.append(pinField(e, "button", "Pin"));
    } else if (e.type === "pot") {
      grid.append(pinField(e, "a", "Analog pin", { analog: true }));
    } else {
      const buses = info.buses.length ? info.buses : [e.port];
      grid.append(field("I²C bus", select(buses.map((port) => [port, port ? "I2C1" : "Bus of the board"]), e.port, (v) => change(e, { port: Number(v) }))),
        field("Module address", select([72, 73, 74, 75].map((a) => [a, `0x${a.toString(16)}`]), e.address, (v) => change(e, { address: Number(v) }))),
        field("Input", select([0, 1, 2, 3].map((c) => [c, `A${c}`]), e.channel, (v) => change(e, { channel: Number(v) }))));
    }
    const turns = e.type !== "button";
    if (turns) {
      const options = isPot(e) ? TURN.filter(([value]) => value !== "preset" && value !== "page") : TURN;
      grid.append(field("Turning", select(options, e.turn || "auto", (turn) => change(e, { turn }))));
    }
    if (e.type === "button" || (e.type === "encoder" && e.button >= 0)) {
      grid.append(field("Pressing", select(PRESS, e.press || "auto", (press) => change(e, { press }))));
    }
    const parts = [grid];
    if (e.type === "ads" && !info.adsActive) {
      parts.push(make("p", { className: "addon-error", textContent: info.adsSaved
        ? "Restart the device to use the ADS1115."
        : "Switch on “ADS1115 for pots” under Audio & I²C first, then restart the device." }));
    }
    const options = make("div", { className: "panel-options" });
    if (turns) options.append(checkbox("Invert direction", e.invert === true, (invert) => change(e, { invert })));
    if (e.type === "encoder") options.append(checkbox("Faster when turned quickly", e.accelerate !== false, (accelerate) => change(e, { accelerate })));
    if (isPot(e)) options.append(calibrationRow(e));
    const remove = make("button", { type: "button", className: "btn-secondary", textContent: "Remove" });
    remove.addEventListener("click", async () => {
      const index = elements.indexOf(e);
      elements.splice(index, 1);
      if (complete(e) && !(await send())) elements.splice(index, 0, e);
      render();
    });
    options.append(remove);
    parts.push(options);
    return parts;
  }

  const controlsOf = (n) => [...$("panelElementList").querySelectorAll(`[data-panel="${n}"] :is(summary, input, select, button)`)];

  function render() {
    const focused = document.activeElement?.closest?.("[data-panel]")?.dataset.panel;
    const focusedIndex = focused ? controlsOf(focused).indexOf(document.activeElement) : -1;
    $("panelAutomatic").checked = automatic;
    $("panelAdd").disabled = elements.length >= MAX;
    const rows = elements.map((e) => {
      const live = make("span", { className: "panel-live" }, make("i"), make("b"));
      const head = make("summary", {}, make("strong", { textContent: e.name ? `Panel ${e.n} · ${e.name}` : `Panel ${e.n}` }),
        make("span", { className: "panel-wiring", textContent: complete(e) ? `${TYPES[e.type]} · ${describe(e)}` : `${TYPES[e.type]} · select its pins` }), live);
      const row = make("details", { className: "panel-element", open: opened.has(e.n) }, head, ...body(e));
      row.dataset.panel = String(e.n);
      row.addEventListener("toggle", () => (row.open ? opened.add(e.n) : opened.delete(e.n)));
      return row;
    });
    $("panelElementList").replaceChildren(...(rows.length ? rows : [make("p", { className: "modal-hint", textContent: "Nothing connected yet. Add an element, then select its pins." })]));
    for (const e of elements) if (positions.has(e.n)) showLive(e.n, "", positions.get(e.n));
    if (focusedIndex >= 0) controlsOf(focused)[focusedIndex]?.focus({ preventScroll: true });
  }

  const positions = new Map(); // pots: last one the device reported
  const timers = new Map();

  function showLive(n, text, position) {
    const live = $("panelElementList").querySelector(`[data-panel="${n}"] .panel-live`);
    if (!live) return;
    live.classList.toggle("is-pot", position >= 0);
    live.style.setProperty("--pos", String(Math.max(0, position) / 127));
    live.querySelector("b").textContent = position >= 0 ? String(Math.round(position)) : text;
  }

  // A movement at the device: shown in the list, to try the wiring.
  function onMessage({ n, turned, pressed, position }) {
    if (position >= 0) positions.set(n, position);
    const text = pressed ? "Pressed" : turned > 0 ? `▶ ${turned}` : turned < 0 ? `◀ ${-turned}` : "";
    showLive(n, text, position);
    clearTimeout(timers.get(n));
    if (!pressed && position < 0) timers.set(n, setTimeout(() => showLive(n, "", -1), 600));
  }

  $("openPanelSettings").addEventListener("click", async () => {
    $("panelError").hidden = true;
    calibration = null;
    $("panelSettingsOverlay").classList.remove("hidden");
    await load();
    render();
  });
  $("panelSettingsClose").addEventListener("click", () => $("panelSettingsOverlay").classList.add("hidden"));
  $("panelAutomatic").addEventListener("change", async (event) => {
    automatic = event.target.checked;
    if (!(await send())) automatic = !automatic;
    render();
  });
  $("panelAdd").addEventListener("click", async () => {
    let n = 1;
    while (elements.some((e) => e.n === n)) ++n;
    if (n > MAX) return;
    const type = $("panelAddType").value;
    const element = { n, type, name: "", a: -1, b: -1, button: -1, pulses: 4, accelerate: true, invert: false, turn: "auto", press: "auto" };
    if (type === "ads") {
      Object.assign(element, { port: info.buses[0] ?? 0, address: 0x48, channel: 0 });
      const taken = (e) => elements.some((o) => o.type === "ads" && o.port === e.port && o.address === e.address && o.channel === e.channel);
      while (taken(element) && element.address <= 0x4B) {
        element.channel = (element.channel + 1) % 4;
        if (element.channel === 0) element.address += 1;
      }
    }
    elements.push(element);
    elements.sort((a, b) => a.n - b.n);
    opened.add(n);
    if (complete(element) && !(await send())) elements.splice(elements.indexOf(element), 1);
    render();
    $("panelElementList").querySelector(`[data-panel="${n}"]`)?.scrollIntoView({ block: "nearest" });
  });

  const FUNCTIONS = { bpm: ["turn", "tempo"], volume: ["turn", "volume"], prev: ["press", "prevPreset"], next: ["press", "nextPreset"] };
  const has = (e, [key, value]) => e[key] === value;
  return {
    load,
    onMessage,
    // The element with a function of the Global MIDI Controls (bpm, volume, prev, next), 0 = none.
    globalElement: (target) => elements.find((e) => has(e, FUNCTIONS[target]))?.n ?? 0,
    // Gives it to element n alone; 0 = to none.
    async bindGlobal(target, n) {
      const [key, value] = FUNCTIONS[target];
      if (n ? !elements.some((e) => e.n === n) : !elements.some((e) => has(e, FUNCTIONS[target]))) return;
      for (const e of elements) {
        if (e.n === n) e[key] = value;
        else if (e[key] === value) e[key] = "auto";
      }
      if (!(await send())) deps.showToast($("panelError").textContent);
    },
  };
}
