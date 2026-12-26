// Faces of the Quantizer, Random, Chaos and Slew nodes on the canvas: their state, controls and
// little pictures. The DSP is in modulator-cores.js; the pictures show the browser's own copy of it.
import {
  MODULATOR_NODES, QUANTIZER_SCALES, QUANTIZER_CUSTOM, RANDOM_MAX_LENGTH, RANDOM_MAX_SEED, CHAOS_MODELS,
  ChaosCore, SlewCore, chaosRateHz, randomLoop, randomRateHz, slewSeconds,
} from "./modulator-cores.js?v=20261226-nodes-1";

const NOTES = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"];
const BLACK = new Set([1, 3, 6, 8, 10]);
const SCALE = 2; // canvas pixels per CSS pixel
const DICE = '<svg viewBox="0 0 24 24" width="14" height="14" aria-hidden="true"><rect x="3" y="3" width="18" height="18" rx="3" fill="none" stroke="currentColor" stroke-width="2"/><g fill="currentColor"><circle cx="8" cy="8" r="1.7"/><circle cx="16" cy="8" r="1.7"/><circle cx="12" cy="12" r="1.7"/><circle cx="8" cy="16" r="1.7"/><circle cx="16" cy="16" r="1.7"/></g></svg>';

const number = (value) => String(Number(value.toPrecision(3)));
const hz = (value) => `${number(value)} Hz`;
const percent = (volts) => `${Math.round(volts * 10)} %`;
const time = (volts) => { const s = slewSeconds(volts); return s < 1 ? `${number(s * 1000)} ms` : `${number(s)} s`; };

// Inputs with a slider of their own next to the port; all 0-10 V.
const PORT_FORMATS = {
  random: { rate: (v) => hz(randomRateHz(v)), smooth: percent, change: percent, probability: percent },
  chaos: { rate: (v) => hz(chaosRateHz(v)), chaos: percent, gain: (v) => `±${number(v / 2)} V` },
  slew: { rise: time, fall: time },
  quantizer: {},
};

// deps: { engine, sendLive(id, params), save(), pushHistory(), isConnected(id, port), refreshVoices() }
export function createModulatorNodes(deps) {
  const states = new Map(); // id -> { type, params, global, view }
  const isModulator = (type) => type in MODULATOR_NODES;
  const element = (id) => document.getElementById(id);

  function create(id, type, el) {
    const state = { type, params: { ...MODULATOR_NODES[type].defaults }, global: false, held: {}, view: { notes: [], trail: [], history: [] } };
    states.set(id, state);
    deps.engine.createNode(id, type, { ...state.params });
    const body = document.createElement("div");
    body.className = `widget-instance-body modulator-body modulator-${type}`;
    FACES[type](id, body, state);
    el.appendChild(body);
  }

  // ---- parameters ----

  function set(id, name, value, { send = true } = {}) {
    const state = states.get(id);
    if (!state || !(name in state.params) || !Number.isFinite(Number(value))) return;
    state.params[name] = MODULATOR_NODES[state.type].param(name, value);
    deps.engine.setParam(id, name, state.params[name]);
    update(id);
    if (send) deps.sendLive(id, { [name]: state.params[name] });
  }

  // One instance for all voices or one each: changes the graph, so the device has to rebuild it.
  function setGlobal(id, on) {
    const state = states.get(id);
    if (!state || state.global === on) return;
    state.global = on;
    update(id);
    deps.refreshVoices();
  }

  function getParams(id) {
    const state = states.get(id);
    if (!state) return {};
    return state.type === "random" || state.type === "chaos" ? { ...state.params, global: state.global } : { ...state.params };
  }

  function applyParams(id, params) {
    const state = states.get(id);
    if (!state || !params) return;
    Object.keys(state.params).forEach((name) => { if (params[name] !== undefined) set(id, name, params[name], { send: false }); });
    if (typeof params.global === "boolean") setGlobal(id, params.global);
  }

  // A value from a knob, button or MIDI cable. Ports with a slider move it, like on every other node.
  function deliver(id, port, value, voiceIndex) {
    const state = states.get(id);
    if (!state || !MODULATOR_NODES[state.type].ports.includes(port)) return;
    if (port in PORT_FORMATS[state.type]) { set(id, port, value); return; }
    const volts = Number(value) || 0;
    if (voiceIndex !== undefined && deps.engine.getVoiceCount(id) > 1) deps.engine.setVoiceParam(id, voiceIndex, `port:${port}`, volts);
    else {
      state.held[port] = volts; // the engine node is replaced when the voice count changes
      deps.engine.setParam(id, `port:${port}`, volts);
    }
  }

  // Tells the browser engine which inputs have a cable; without one a port falls back to the node's own setting.
  function syncPorts() {
    states.forEach((state, id) => {
      MODULATOR_NODES[state.type].ports.forEach((port) => {
        if (port in PORT_FORMATS[state.type]) return;
        const wired = deps.isConnected(id, port);
        if (!wired) delete state.held[port];
        deps.engine.setParam(id, "portWired", { port, wired, value: state.held[port] ?? 0 });
      });
    });
  }

  // ---- controls ----

  function guard(control) {
    ["mousedown", "click", "dblclick"].forEach((name) => control.addEventListener(name, (e) => e.stopPropagation()));
    return control;
  }

  function slider(id, name, min, max, step) {
    const input = guard(document.createElement("input"));
    input.type = "range";
    input.className = "port-slider";
    Object.assign(input, { min: String(min), max: String(max), step: String(step) });
    input.dataset.param = name;
    input.addEventListener("input", () => set(id, name, input.value));
    input.addEventListener("change", () => deps.save());
    const value = document.createElement("span");
    value.className = "port-value";
    value.dataset.value = name;
    return [input, value];
  }

  function row(label, ...controls) {
    const line = document.createElement("div");
    line.className = "modulator-row";
    const text = document.createElement("span");
    text.className = "port-label";
    text.textContent = label;
    line.append(text, ...controls);
    controls.forEach((c) => { if (c.matches("input, select") && !c.ariaLabel) c.ariaLabel = label; });
    return line;
  }

  function select(id, name, options, label) {
    const box = guard(document.createElement("select"));
    box.className = "modulator-select";
    box.ariaLabel = label;
    box.dataset.param = name;
    options.forEach(([value, text]) => box.add(new Option(text, value)));
    box.addEventListener("change", () => { deps.pushHistory(); set(id, name, box.value); deps.save(); });
    return box;
  }

  function choice(id, name, labels) {
    const group = document.createElement("div");
    group.className = "modulator-choice";
    group.dataset.choice = name;
    labels.forEach((text, value) => {
      const button = guard(document.createElement("button"));
      button.type = "button";
      button.textContent = text;
      button.addEventListener("click", () => { deps.pushHistory(); set(id, name, value); deps.save(); });
      group.appendChild(button);
    });
    return group;
  }

  function toggle(label, role, title, onChange) {
    const box = guard(document.createElement("label"));
    box.className = "switch";
    box.title = title;
    const input = document.createElement("input");
    input.type = "checkbox";
    input.dataset.toggle = role;
    input.ariaLabel = label;
    input.addEventListener("change", () => { deps.pushHistory(); onChange(input.checked); deps.save(); });
    const track = document.createElement("span");
    track.className = "switch-track";
    box.append(input, track);
    return row(label, box);
  }

  const globalToggle = (id) => toggle("Global", "global", "On: one movement for all voices. Off: every voice has its own.", (on) => setGlobal(id, on));

  function canvas(width, height) {
    const c = document.createElement("canvas");
    c.className = "modulator-canvas";
    c.width = width * SCALE;
    c.height = height * SCALE;
    c.style.width = `${width}px`;
    c.style.height = `${height}px`;
    return c;
  }

  const FACES = {
    quantizer(id, body) {
      const head = document.createElement("div");
      head.className = "modulator-head";
      head.append(select(id, "rootNote", NOTES.map((n, i) => [i, n]), "Root"),
        select(id, "scaleType", QUANTIZER_SCALES.map(([n], i) => [i, n]), "Scale"));
      const keys = document.createElement("div");
      keys.className = "quantizer-keys";
      NOTES.forEach((name, note) => {
        const key = guard(document.createElement("button"));
        key.type = "button";
        key.className = BLACK.has(note) ? "black" : "white";
        key.dataset.note = note;
        key.title = name;
        key.ariaLabel = name;
        key.addEventListener("click", () => toggleKey(id, note));
        keys.appendChild(key);
      });
      body.append(head, keys, row("Range", ...slider(id, "range", 0, 10, 0.1)), row("Semitones", ...slider(id, "semitones", -24, 24, 1)));
    },
    random(id, body) {
      const seed = guard(document.createElement("input"));
      seed.type = "number";
      seed.className = "modulator-seed";
      Object.assign(seed, { min: "0", max: String(RANDOM_MAX_SEED), step: "1" });
      seed.dataset.param = "seed";
      seed.addEventListener("change", () => { deps.pushHistory(); set(id, "seed", seed.value); deps.save(); });
      const dice = guard(document.createElement("button"));
      dice.type = "button";
      dice.className = "modulator-dice";
      dice.title = "New random loop";
      dice.ariaLabel = dice.title;
      dice.innerHTML = DICE;
      dice.addEventListener("click", () => { deps.pushHistory(); set(id, "seed", Math.floor(Math.random() * (RANDOM_MAX_SEED + 1))); deps.save(); });
      const lengths = [[0, "Off"], ...Array.from({ length: RANDOM_MAX_LENGTH - 1 }, (_, i) => [i + 2, `${i + 2} steps`])];
      body.append(canvas(296, 64), row("Loop", select(id, "length", lengths, "Loop")), row("Seed", seed, dice),
        row("Min", ...slider(id, "min", 0, 10, 0.01)), row("Max", ...slider(id, "max", 0, 10, 0.01)),
        row("Gate Length", ...slider(id, "gateLength", 1, 100, 1)), globalToggle(id));
    },
    chaos(id, body) {
      body.append(choice(id, "model", CHAOS_MODELS), canvas(200, 150), globalToggle(id));
    },
    slew(id, body) {
      body.append(choice(id, "exponential", ["Linear", "Exponential"]), canvas(200, 60),
        toggle("Link", "link", "Fall follows Rise.", (on) => set(id, "link", on ? 1 : 0)));
    },
  };

  // The slider next to a port on the left side of the node.
  function addPortControl(id, type, port, line) {
    if (port.id in PORT_FORMATS[type]) line.append(...slider(id, port.id, 0, 10, 0.01));
  }

  function scaleMask({ scaleType, customMask }) {
    return scaleType === QUANTIZER_CUSTOM ? customMask : QUANTIZER_SCALES[scaleType][1];
  }

  function toggleKey(id, note) {
    const { params } = states.get(id);
    const mask = scaleMask(params) ^ (1 << ((note - params.rootNote + 12) % 12));
    if (mask === 0) return; // at least one note has to stay
    deps.pushHistory();
    set(id, "customMask", mask);
    set(id, "scaleType", QUANTIZER_CUSTOM);
    deps.save();
  }

  // ---- display ----

  function valueText({ type, params }, name) {
    if (name in PORT_FORMATS[type]) return PORT_FORMATS[type][name](params[name]);
    if (name === "range") return `${number(params.range)} oct`;
    if (name === "semitones") return params.semitones > 0 ? `+${params.semitones}` : String(params.semitones);
    if (name === "gateLength") return `${Math.round(params.gateLength)} %`;
    return `${number(params[name])} V`;
  }

  function update(id) {
    const state = states.get(id), el = element(id);
    if (!state || !el) return;
    const { type, params } = state;
    el.querySelectorAll("[data-param]").forEach((control) => { control.value = String(params[control.dataset.param]); });
    el.querySelectorAll("[data-value]").forEach((span) => { span.textContent = valueText(state, span.dataset.value); });
    el.querySelectorAll("[data-choice]").forEach((group) => [...group.children].forEach((button, value) => {
      button.classList.toggle("active", params[group.dataset.choice] === value);
      button.ariaPressed = String(params[group.dataset.choice] === value);
    }));
    el.querySelectorAll("[data-toggle]").forEach((box) => { box.checked = box.dataset.toggle === "global" ? state.global : params.link === 1; });
    if (type === "slew") {
      el.classList.toggle("slew-linked", params.link === 1);
      const fall = el.querySelector('[data-param="fall"]');
      if (fall) {
        fall.disabled = params.link === 1;
        if (params.link) { fall.value = String(params.rise); el.querySelector('[data-value="fall"]').textContent = time(params.rise); }
      }
      drawSlew(el, params);
    }
    if (type === "quantizer") {
      const mask = scaleMask(params);
      el.querySelectorAll(".quantizer-keys button").forEach((key) => {
        const on = (mask >> ((Number(key.dataset.note) - params.rootNote + 12) % 12)) & 1;
        key.classList.toggle("on", !!on);
        key.classList.toggle("root", Number(key.dataset.note) === params.rootNote);
        key.ariaPressed = String(!!on);
      });
    }
    if (type === "random") drawRandom(el, state, null);
    if (type === "chaos") { state.view.path = null; drawChaos(el, state, null); }
  }

  function begin(el) {
    const c = el.querySelector(".modulator-canvas");
    if (!c) return null;
    const g = c.getContext("2d");
    g.clearRect(0, 0, c.width, c.height);
    g.lineWidth = SCALE * 1.5;
    g.lineJoin = "round";
    return { g, w: c.width, h: c.height };
  }
  const line = (g, points) => { g.beginPath(); points.forEach(([x, y], i) => (i ? g.lineTo(x, y) : g.moveTo(x, y))); g.stroke(); };
  const ACCENT = "#38bdf8", FAINT = "#475569";

  // A gate going up and down again, limited by the current settings.
  function drawSlew(el, params) {
    const view = begin(el);
    if (!view) return;
    const { g, w, h } = view, pad = 4 * SCALE;
    const seconds = Math.max(slewSeconds(params.rise), params.link ? 0 : slewSeconds(params.fall), 1e-3);
    const n = w - 2 * pad, rate = n / (seconds * 2.4), core = new SlewCore(params);
    const input = Float32Array.from({ length: n }, (_, i) => (i > n * 0.04 && i < n * 0.5 ? 10 : 0)), out = new Float32Array(n);
    core.render([input], [out], n, rate);
    const y = (v) => h - pad - (v / 10) * (h - 2 * pad);
    g.strokeStyle = FAINT;
    line(g, [...input].map((v, i) => [pad + i, y(v)]));
    g.strokeStyle = ACCENT;
    line(g, [...out].map((v, i) => [pad + i, y(v)]));
  }

  function drawRandom(el, { params, view: memory }, core) {
    const view = begin(el);
    if (!view) return;
    const { g, w, h } = view, pad = 3 * SCALE;
    const y = (v) => h - pad - (v / 10) * (h - 2 * pad);
    if (params.length > 0) {
      const loop = core ? core.loop : randomLoop(params.seed), step = (w - 2 * pad) / params.length;
      for (let i = 0; i < params.length; i += 1) {
        const top = y(params.min + loop[i].value * (params.max - params.min)), x = pad + i * step;
        const gate = loop[i].gate < params.probability / 10;
        g.fillStyle = core && core.position === i ? "#f8fafc" : gate ? ACCENT : FAINT;
        g.fillRect(x + SCALE, Math.min(top, h - pad - 2 * SCALE), step - 2 * SCALE, Math.max(h - pad - top, 2 * SCALE));
      }
      return;
    }
    if (core) { memory.history.push(core.output); if (memory.history.length > 150) memory.history.shift(); }
    g.strokeStyle = ACCENT;
    line(g, memory.history.map((v, i) => [pad + (i * (w - 2 * pad)) / 149, y(v)]));
  }

  function drawChaos(el, state, core) {
    const view = begin(el);
    if (!view) return;
    const { g, w, h } = view, pad = 6 * SCALE;
    const at = ([x, , z]) => [w / 2 + x * (w / 2 - pad), h / 2 - z * (h / 2 - pad)];
    if (!state.view.path) {
      const sketch = new ChaosCore(state.params), amount = state.params.chaos / 10;
      for (let i = 0; i < 300; i += 1) sketch.advance(0.05, amount);
      state.view.path = Array.from({ length: 1400 }, () => at(sketch.advance(0.025, amount)));
      state.view.trail = [];
    }
    g.strokeStyle = "rgba(100, 116, 139, 0.45)";
    g.lineWidth = SCALE * 0.6;
    line(g, state.view.path);
    if (!core || !core.axes) return;
    const { trail } = state.view;
    trail.push(at(core.axes));
    if (trail.length > 24) trail.shift();
    g.lineWidth = SCALE * 1.8;
    for (let i = 1; i < trail.length; i += 1) {
      g.strokeStyle = `rgba(56, 189, 248, ${i / trail.length})`;
      line(g, [trail[i - 1], trail[i]]);
    }
    const [x, y] = trail[trail.length - 1];
    g.fillStyle = "#f8fafc";
    g.beginPath();
    g.arc(x, y, SCALE * 2.5, 0, 2 * Math.PI);
    g.fill();
  }

  // Follows the sound; called by the editor's meter loop (about 30 times a second).
  function tick() {
    states.forEach((state, id) => {
      const el = element(id);
      if (!el || el.offsetParent === null || !deps.engine.isRunning()) return;
      const cores = deps.engine.getModulatorCores(id);
      if (!cores.length) return;
      if (state.type === "random") drawRandom(el, state, cores[0]);
      if (state.type === "chaos") drawChaos(el, state, cores[0]);
      if (state.type === "quantizer") {
        const { view } = state;
        // With several voices the key of the last one that moved lights up.
        cores.forEach((core, voice) => { if (view.notes[voice] !== core.sounding) { view.notes[voice] = core.sounding; view.lit = core.sounding; } });
        const lit = deps.isConnected(id, "in") && view.lit >= 0 ? view.lit % 12 : -1;
        el.querySelectorAll(".quantizer-keys button").forEach((key) => key.classList.toggle("lit", Number(key.dataset.note) === lit));
      }
    });
  }

  return {
    isModulator, create, update, deliver, getParams, applyParams, addPortControl, syncPorts, tick,
    remove: (id) => states.delete(id),
    // One instance for all voices, so nothing behind it is per voice because of it.
    isShared: (id) => states.get(id)?.global === true,
    perVoiceIds: () => [...states].filter(([, s]) => (s.type === "random" || s.type === "chaos") && !s.global).map(([id]) => id),
  };
}
