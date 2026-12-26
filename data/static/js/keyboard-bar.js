// Keyboard at the bottom of the editor (View menu > "Show Keyboard"): plays the device with the
// mouse, a touch screen or the computer's keyboard. Self-contained: main.js passes the functions
// that send, and sees the notes come back like those of any other MIDI source.

const STORE_KEY = "espressynth.keyboardBar";
const OCTAVES = 3;
const MAX_FIRST = 84;
const BLACK = [1, 3, 6, 8, 10];
const isBlack = (note) => BLACK.includes(note % 12);
const NOTE_NAMES = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"];
export const noteLabel = (note) => `${NOTE_NAMES[note % 12]}${Math.floor(note / 12) - 1}`; // 60 = "C4"

// By position, whatever is printed on the keys: semitones above the middle octave.
export const PC_KEYS = {
  KeyA: 0, KeyW: 1, KeyS: 2, KeyE: 3, KeyD: 4, KeyF: 5, KeyT: 6, KeyG: 7, KeyY: 8, KeyH: 9, KeyU: 10, KeyJ: 11, KeyK: 12,
};
const PC_OCTAVE = { KeyZ: -12, KeyX: 12 };

// Same rule as NoteSurface::velocity(): near the bottom of a key = loud.
export const velocityAt = (part) => Math.round(30 + 97 * Math.min(1, Math.max(0, part)));

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

// send(message): { midiType, channel, note, velocity } as in the device's "midiTest". blocked(): a dialog is open.
export function createKeyboardBar({ bar, button, menuItem, send, blocked }) {
  const settings = { open: false, first: 48, channel: 0, velocity: 100, strips: true };
  try {
    const stored = JSON.parse(localStorage.getItem(STORE_KEY)) || {};
    for (const key of Object.keys(settings)) if (typeof stored[key] === typeof settings[key]) settings[key] = stored[key];
  } catch (err) { /* nothing usable stored */ }
  const clampInt = (value, min, max) => Math.min(max, Math.max(min, Math.round(value) || 0));
  settings.first = Math.floor(clampInt(settings.first, 0, MAX_FIRST) / 12) * 12;
  settings.channel = clampInt(settings.channel, 0, 15);
  settings.velocity = clampInt(settings.velocity, 1, 127);
  const store = () => localStorage.setItem(STORE_KEY, JSON.stringify(settings));

  // Who holds a note: "pc:<code>", "p:<pointer id>" or "hold". It ends with the last one.
  const held = new Map(); // "channel:note" -> Set of holders
  let hold = false;
  let keyNodes = new Map(); // note -> element
  const labels = { ...Object.fromEntries([...Object.keys(PC_KEYS), ...Object.keys(PC_OCTAVE)].map((code) => [code, code.slice(3)])) };
  if (/^(de|cs|hu|sk|sl|hr)\b/i.test(navigator.language || "")) [labels.KeyY, labels.KeyZ] = ["Z", "Y"];

  const lit = (note) => held.has(`${settings.channel}:${note}`);
  const light = (note) => keyNodes.get(note)?.classList.toggle("lit", lit(note));

  function start(holder, note, velocity) {
    const key = `${settings.channel}:${note}`;
    const holders = held.get(key);
    if (hold) {
      if (holders?.delete("hold")) return finish(key, holders);
      holder = "hold";
    }
    if (holders) send({ midiType: "note_off", channel: settings.channel, note, velocity: 0 }); // struck again
    held.set(key, (holders || new Set()).add(holder));
    send({ midiType: "note_on", channel: settings.channel, note, velocity });
    light(note);
  }
  function finish(key, holders) {
    if (holders.size > 0) return;
    held.delete(key);
    const [channel, note] = key.split(":").map(Number);
    send({ midiType: "note_off", channel, note, velocity: 0 });
    light(note);
  }
  function end(holder) {
    for (const [key, holders] of [...held]) if (holders.delete(holder)) finish(key, holders);
  }
  function releaseAll() {
    pointers.clear();
    for (const [key, holders] of [...held]) {
      holders.clear();
      finish(key, holders);
    }
    bend.rest();
  }

  // ---- Toolbar ----
  const tools = el("div", "keyboard-bar-tools");
  const tool = (text, title, onClick) => {
    const node = el("button", "param-autosave-btn", text);
    node.type = "button";
    node.title = title;
    node.addEventListener("click", () => {
      onClick();
      node.blur();
    });
    return node;
  };
  const range = el("span", "keyboard-bar-range");
  const holdButton = tool("Hold", "A key sounds until it is pressed again", () => {
    hold = !hold;
    holdButton.setAttribute("aria-pressed", hold);
    if (!hold) end("hold");
  });
  holdButton.setAttribute("aria-pressed", "false");
  const channel = el("select");
  channel.title = "MIDI channel";
  for (let i = 0; i < 16; ++i) channel.add(new Option(`Ch ${i + 1}`, i, false, i === settings.channel));
  channel.addEventListener("change", () => {
    releaseAll();
    settings.channel = Number(channel.value);
    store();
    channel.blur(); // the computer's keyboard plays again
  });
  const velocity = el("input");
  velocity.type = "range";
  velocity.min = 1;
  velocity.max = 127;
  velocity.value = settings.velocity;
  const velocityText = el("span", "", `Keys vel. ${settings.velocity}`);
  velocity.addEventListener("input", () => {
    settings.velocity = Number(velocity.value);
    velocityText.textContent = `Keys vel. ${settings.velocity}`;
  });
  velocity.addEventListener("change", () => {
    store();
    velocity.blur();
  });
  const velocityLabel = el("label", "keyboard-bar-velocity");
  velocityLabel.title = "Velocity of notes played with the computer's keyboard. With the mouse it depends on where the key is hit: louder near its lower end.";
  velocityLabel.append(velocityText, velocity);
  const stripsButton = tool("Bend / Mod", "Show the pitch bend and modulation strips", () => {
    settings.strips = !settings.strips;
    store();
    showStrips();
  });
  const close = tool("×", "Close the keyboard", () => setOpen(false));
  close.classList.add("keyboard-bar-close");
  const shiftOctave = (semitones) => {
    const first = settings.first + semitones;
    if (first < 0 || first > MAX_FIRST) return;
    settings.first = first;
    store();
    renderKeys(); // sounding notes go on until they are released
  };
  const down = tool("−", "Octave down", () => shiftOctave(-12)), up = tool("+", "Octave up", () => shiftOctave(12));
  const octave = el("div", "keyboard-bar-octave");
  octave.append(down, range, up);
  tools.append(octave, holdButton, channel, velocityLabel, stripsButton, close);

  // ---- Pitch bend (springs back) and modulation (stays) ----
  function strip(name, rest, onValue) {
    const node = el("div", "keyboard-bar-strip");
    node.title = name === "Bend" ? "Pitch bend" : "Modulation (CC 1)";
    const cap = el("div", "keyboard-bar-cap");
    node.append(el("span", "", name), cap);
    let value = rest, origin = null, frame = 0;
    const show = () => { cap.style.bottom = `calc(${value * 100}% - ${value * 14}px)`; };
    const set = (next) => {
      next = Math.min(1, Math.max(0, next));
      if (next === value) return;
      value = next;
      show();
      if (!frame) frame = requestAnimationFrame(() => { // at most one message per frame
        frame = 0;
        onValue(value);
      });
    };
    const from = (event) => {
      const box = node.getBoundingClientRect();
      const at = 1 - (event.clientY - box.top - 7) / (box.height - 14);
      if (name === "Mod") return at;
      return rest + at - (origin ??= at);
    };
    node.addEventListener("pointerdown", (event) => {
      event.preventDefault();
      node.setPointerCapture(event.pointerId);
      origin = null;
      set(from(event));
    });
    node.addEventListener("pointermove", (event) => { if (node.hasPointerCapture(event.pointerId)) set(from(event)); });
    const release = () => { if (name === "Bend") set(rest); };
    node.addEventListener("lostpointercapture", release);
    show();
    return { node, rest: release };
  }
  const bend = strip("Bend", 0.5, (value) => {
    const wire = Math.min(16383, Math.round(value * 16384));
    send({ midiType: "pitch_bend", channel: settings.channel, note: wire & 127, velocity: wire >> 7 });
  });
  const modulation = strip("Mod", 0, (value) => send({ midiType: "cc", channel: settings.channel, note: 1, velocity: Math.round(value * 127) }));
  const strips = el("div", "keyboard-bar-strips");
  strips.append(bend.node, modulation.node);
  const showStrips = () => {
    strips.hidden = !settings.strips;
    stripsButton.setAttribute("aria-pressed", settings.strips);
  };

  // ---- Keys ----
  const keys = el("div", "keyboard-bar-keys");
  function renderKeys() {
    keyNodes = new Map();
    const pcNames = new Map(Object.entries(PC_KEYS).map(([code, offset]) => [settings.first + 12 + offset, labels[code]]));
    const whites = OCTAVES * 7;
    let position = 0;
    const nodes = [];
    for (let note = settings.first; note < settings.first + OCTAVES * 12 && note < 128; ++note) {
      const black = isBlack(note);
      const node = el("div", `keyboard-bar-key ${black ? "black" : "white"}`);
      node.dataset.note = note;
      node.style.left = `${((black ? position - 0.3 : position++) / whites) * 100}%`;
      node.style.width = `${((black ? 0.6 : 1) / whites) * 100}%`;
      if (pcNames.has(note)) node.append(el("span", "keyboard-bar-pc", pcNames.get(note)));
      if (note % 12 === 0) node.append(el("span", "keyboard-bar-name", noteLabel(note)));
      keyNodes.set(note, node);
      nodes.push(node);
    }
    keys.replaceChildren(...nodes);
    keyNodes.forEach((_, note) => light(note));
    range.textContent = `${noteLabel(settings.first)} – ${noteLabel(settings.first + OCTAVES * 12 - 1)}`;
    down.disabled = settings.first === 0;
    up.disabled = settings.first >= MAX_FIRST;
  }

  const pointers = new Map(); // pointer id -> note
  const noteAt = (event) => {
    const node = document.elementFromPoint(event.clientX, event.clientY)?.closest(".keyboard-bar-key");
    if (!node || !keys.contains(node)) return null;
    const box = node.getBoundingClientRect();
    return { note: Number(node.dataset.note), velocity: velocityAt((event.clientY - box.top) / box.height) };
  };
  keys.addEventListener("pointerdown", (event) => {
    if (event.button !== 0) return;
    event.preventDefault();
    document.activeElement?.blur?.(); // out of an input field: the computer's keyboard plays now
    const hit = noteAt(event);
    if (!hit) return;
    keys.setPointerCapture(event.pointerId);
    pointers.set(event.pointerId, hit.note);
    start(`p:${event.pointerId}`, hit.note, hit.velocity);
  });
  keys.addEventListener("pointermove", (event) => {
    if (hold || !pointers.has(event.pointerId)) return;
    const hit = noteAt(event);
    if (!hit || hit.note === pointers.get(event.pointerId)) return;
    end(`p:${event.pointerId}`);
    pointers.set(event.pointerId, hit.note);
    start(`p:${event.pointerId}`, hit.note, hit.velocity);
  });
  keys.addEventListener("lostpointercapture", (event) => {
    pointers.delete(event.pointerId);
    end(`p:${event.pointerId}`);
  });

  // ---- The computer's keyboard ----
  const typing = () => {
    const node = document.activeElement;
    return Boolean(node && (node.isContentEditable || ["INPUT", "SELECT", "TEXTAREA"].includes(node.tagName)));
  };
  document.addEventListener("keydown", (event) => {
    if (!settings.open || event.ctrlKey || event.metaKey || event.altKey || typing() || blocked()) return;
    if (!(event.code in PC_KEYS) && !(event.code in PC_OCTAVE)) return;
    event.preventDefault();
    if (event.repeat) return;
    const printed = event.key.length === 1 ? event.key.toUpperCase() : "";
    if (printed && labels[event.code] !== printed) { // another keyboard layout than expected
      labels[event.code] = printed;
      renderKeys();
    }
    if (event.code in PC_OCTAVE) return shiftOctave(PC_OCTAVE[event.code]);
    const note = settings.first + 12 + PC_KEYS[event.code];
    if (note < 128) start(`pc:${event.code}`, note, settings.velocity);
  });
  document.addEventListener("keyup", (event) => {
    if (event.code in PC_KEYS) end(`pc:${event.code}`);
  });
  // Without the focus no key release arrives any more.
  window.addEventListener("blur", releaseAll);
  window.addEventListener("pagehide", releaseAll);
  document.addEventListener("visibilitychange", () => { if (document.hidden) releaseAll(); });

  function setOpen(open) {
    settings.open = open;
    store();
    if (!open) releaseAll();
    bar.classList.toggle("hidden", !open);
    button.setAttribute("aria-pressed", open);
    button.classList.toggle("active", open);
    menuItem.checked = open;
  }
  button.addEventListener("click", () => {
    setOpen(!settings.open);
    button.blur();
  });
  menuItem.addEventListener("change", () => {
    setOpen(menuItem.checked);
    menuItem.blur();
  });

  const body = el("div", "keyboard-bar-body");
  body.append(strips, keys);
  bar.append(tools, body);
  renderKeys();
  showStrips();
  setOpen(settings.open);
  return { releaseAll };
}
