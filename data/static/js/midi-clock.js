// Play/Stop with the incoming MIDI clock (header) and the device-wide MIDI switches (Settings > MIDI & Clock).
// The device owns all of it (main/features/midi, main/audio/engine/Transport.h); this side shows and changes it.

const $ = (id) => document.getElementById(id);
const PLAY = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M7 4 L20 12 L7 20 Z" fill="currentColor"/></svg>';
const STOP = '<svg viewBox="0 0 24 24" aria-hidden="true"><rect x="5" y="5" width="14" height="14" fill="currentColor"/></svg>';

const SWITCHES = [
  ["sendClock", "Send clock", "MIDI clock with start and stop to everything that is connected. The clock also runs while stopped. With an external clock, that one is passed on."],
  ["sendPlayed", "Send played notes", "Notes from the display's Play page and pads and from the keyboard in the browser."],
  ["thru", "MIDI thru", "Passes incoming notes, controllers, pitch bend and program changes on to the other connections, never back to the sender."],
  ["ccFeedback", "CC feedback", "Sends the value of a learned control back to the controllers, for motor faders and LED rings. Some keyboards crash from it: switch it off again if yours does."],
  ["programChange", "Program Change selects preset", "An incoming Program Change loads the preset with that number, see “Program numbers” below. Changes that are not saved are treated as with Previous/Next preset."],
];

// deps: { send(run), showToast(text), onChange() }
export function createMidiClock(deps) {
  const state = { running: false, external: false, clockPresent: false, tempo: 0 };
  const button = $("transportBtn");

  function showButton() {
    button.innerHTML = state.running ? STOP : PLAY;
    button.classList.toggle("running", state.running);
    button.setAttribute("aria-pressed", String(state.running));
    button.setAttribute("aria-label", state.running ? "Stop" : "Play");
    button.title = state.running
      ? "Stop the clock"
      : "Play: starts everything that follows the clock's Run output, on step one";
  }

  // The device's "masterClock" message.
  function apply(data) {
    const before = JSON.stringify(state);
    state.running = data.running === true;
    state.external = data.external === true;
    state.clockPresent = data.clockPresent === true;
    state.tempo = Number(data.tempo) || 0;
    if (JSON.stringify(state) === before) return;
    showButton();
    deps.onChange();
  }

  button.addEventListener("click", () => deps.send(!state.running));
  showButton();

  // ---- Settings > MIDI & Clock: every switch works at once, like on the display ----

  const box = $("midiSwitches");
  const source = $("midiClockSource");
  const port = $("midiUsbPort");
  const channel = $("midiProgramChannel");
  channel.append(...Array.from({ length: 17 }, (_, i) => new Option(i === 0 ? "All" : String(i), String(i))));
  const boxes = new Map();
  for (const [key, label, hint] of SWITCHES) {
    const row = document.createElement("label");
    row.className = "modal-field modal-field-checkbox";
    row.title = hint;
    const input = document.createElement("input");
    input.type = "checkbox";
    input.addEventListener("change", () => save({ [key]: input.checked }));
    const text = document.createElement("span");
    text.textContent = label;
    row.append(input, text);
    const note = document.createElement("p");
    note.className = "modal-field-hint";
    note.textContent = hint;
    box.append(row, note);
    boxes.set(key, input);
  }
  source.addEventListener("change", () => save({ externalClock: source.value === "external" }));
  channel.addEventListener("change", () => save({ programChannel: Number(channel.value) }));
  port.addEventListener("change", () => save({ computerPort: port.value === "midi" }));

  function show(settings) {
    boxes.forEach((input, key) => { input.checked = settings[key] === true; });
    source.value = settings.externalClock ? "external" : "internal";
    port.value = settings.computerPort ? "midi" : "console";
    channel.value = String(settings.programChannel ?? 0);
    $("midiUsbPortRow").hidden = !settings.hasComputerPort;
    $("midiRestart").hidden = settings.computerPort === settings.computerPortActive;
    $("midiFlashing").hidden = !settings.computerPortActive;
    $("settingsMidiSection").hidden = false;
  }

  async function request(options) {
    const res = await fetch("/api/settings/midi", options);
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    const settings = await res.json();
    if (typeof settings.sendClock !== "boolean") throw new Error("not supported by this firmware");
    show(settings);
  }

  async function load() {
    try {
      await request();
    } catch {
      $("settingsMidiSection").hidden = true;
    }
  }

  async function save(change) {
    try {
      await request({ method: "POST", body: JSON.stringify(change) });
    } catch (err) {
      deps.showToast(`The MIDI setting was not saved: ${err.message}`);
      load(); // the switches show what the device has
    }
  }

  async function restart(query) {
    try {
      const res = await fetch(`/api/system/restart${query}`, { method: "POST" });
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      deps.showToast("The device restarts…");
    } catch (err) {
      deps.showToast(`Restart failed: ${err.message}`);
    }
  }
  $("midiRestart").addEventListener("click", () => {
    if (confirm("Restart the device now? The sound stops, and changes that are not saved are lost.")) restart("");
  });
  $("midiFlashing").addEventListener("click", () => {
    if (confirm("Restart with the USB port as console, for flashing? The sound stops, and changes that are not saved are lost. The restart after it brings the MIDI port back.")) restart("?flashing=1");
  });

  return { apply, load, state, tempo: (bpm) => (state.external && state.tempo > 0 ? state.tempo : bpm) };
}

// ---- MIDI-Out node ----

export const MIDI_OUT_DEFAULTS = { channel: 1, target: 0, cc1: 1, cc2: 74 };
const TARGETS = ["All connections", "USB device", "Bluetooth", "Computer"];

// deps: { sendLive(id, params), save(), pushHistory() }
export function createMidiOut(deps) {
  const states = new Map(); // id -> { params, inputs }
  const limit = (name, value) => {
    const [min, max] = { channel: [1, 16], target: [0, TARGETS.length - 1], cc1: [0, 127], cc2: [0, 127] }[name];
    return Math.min(max, Math.max(min, Math.round(value)));
  };

  function set(id, name, value) {
    const state = states.get(id);
    if (!state || !(name in state.params) || !Number.isFinite(Number(value))) return;
    state.params[name] = limit(name, Number(value));
    state.inputs[name].value = String(state.params[name]);
  }

  function create(id, el) {
    const state = { params: { ...MIDI_OUT_DEFAULTS }, inputs: {} };
    states.set(id, state);
    const body = document.createElement("div");
    body.className = "widget-instance-body modulator-body midi-out-body";
    const row = (name, label, input) => {
      const line = document.createElement("label");
      line.className = "modulator-row";
      const text = document.createElement("span");
      text.className = "port-label";
      text.textContent = label;
      input.addEventListener("pointerdown", (e) => e.stopPropagation());
      input.addEventListener("mousedown", (e) => e.stopPropagation());
      input.addEventListener("change", () => {
        deps.pushHistory();
        set(id, name, input.value === "" ? state.params[name] : input.value);
        deps.sendLive(id, { [name]: state.params[name] });
        deps.save();
      });
      state.inputs[name] = input;
      line.append(text, input);
      body.append(line);
    };
    const choice = (entries) => {
      const select = document.createElement("select");
      entries.forEach(([value, text]) => select.add(new Option(text, value)));
      return select;
    };
    const controller = () => Object.assign(document.createElement("input"), { type: "number", min: 0, max: 127, step: 1, className: "modulator-seed" });
    row("channel", "Channel", choice(Array.from({ length: 16 }, (_, i) => [i + 1, `Channel ${i + 1}`])));
    row("target", "Send to", choice(TARGETS.map((text, i) => [i, text])));
    row("cc1", "CC 1 number", controller());
    row("cc2", "CC 2 number", controller());
    el.appendChild(body);
    for (const name of Object.keys(state.params)) set(id, name, state.params[name]);
  }

  return {
    create,
    remove: (id) => states.delete(id),
    getParams: (id) => ({ ...states.get(id)?.params }),
    applyParams: (id, params) => { for (const [name, value] of Object.entries(params || {})) set(id, name, value); },
  };
}
