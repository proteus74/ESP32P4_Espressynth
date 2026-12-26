// Page layout editor for the touch display (Edit menu > "Edit UI Layout", edits the active page).
// Places the page's controls, VU meters, sequencers, envelopes, text labels, boxes and page navigation buttons in the pixels
// of the display's page area. The result is stored per page in the preset ("lcdLayouts") and
// drawn by main/features/display/PageControlsView.h, the first item at the back. Self-contained: main.js passes the page's
// controls in and saves what onSave receives.

import { QUANTIZER_CUSTOM, QUANTIZER_SCALES } from "./modulator-cores.js?v=20261226-nodes-1";
import { noteLabel } from "./keyboard-bar.js?v=20261226-keys-1";

const MIN_W = 40;
const MIN_H = 24;
const MIN_VISIBLE = 16; // elements may hang over the page edge, but this much stays on the page
const STAGE_MARGIN = 40; // screen px around the page
const EDGE_SNAP = 6; // screen px
const DOUBLE_CLICK_MS = 400;
const MAX_ITEMS = 96;
const MAX_VIEWS = 16; // sequencers and envelopes per page (UI_PAGE_VIEW_CAPACITY)
const MAX_NOTES = 4; // keyboards and pads per page (UI_LAYOUT_NOTES_CAPACITY)
const MAX_PAD_NAME = 11;
const MIN_TOUCH = 24; // px of a cell or step slider that a finger still hits
const MAX_TEXT_BYTES = 47;
const MAX_UNDO = 50;
const MIN_ZOOM = 0.25;
const MAX_ZOOM = 4;
const GRID_SIZES = [4, 8, 10, 16, 20];
const DEFAULT_FONTS = [12, 14, 16, 18, 24, 28, 30, 36, 40, 48];
// Page areas of the known displays, offered when the device has none.
const KNOWN_DISPLAYS = [
  { label: "800 × 480", w: 615, h: 396 },
  { label: "1024 × 600", w: 839, h: 516 },
  { label: "1280 × 800", w: 1095, h: 716 },
];

// Mirrors touch_ui_theme.hpp / touch_ui_widgets.hpp.
const CARD_W = 155;
const CARD_H = 95;
const LINE_HEIGHTS = { 12: 15, 14: 16, 16: 18, 18: 21, 24: 27, 28: 30, 30: 33, 36: 40, 40: 44, 48: 52 };
const lineHeight = (size) => LINE_HEIGHTS[size] || Math.ceil(size * 1.12);
const THEME = { accent: "#ff8c1a", text: "#e6e8eb", button: "#282c33", card: "#15181c", line: "#2c323b", groove: "#07080a", cap: "#c8ccd2", dim: "#515760",
  view: "#38bdf8", play: "#4ade80", muted: "#8b94a1" };

const clamp = (value, min, max) => Math.min(Math.max(value, min), Math.max(min, max));
const controlKey = (item) => `${item.t}:${item.id}:${item.i}`;
const isView = (item) => ["grid", "steps", "env"].includes(item.t);
const isControl = (item) => ["knob", "button", "updown", "vu"].includes(item.t) || isView(item);

const isNotes = (item) => item.t === "keys" || item.t === "pads";

// ---- Keyboard and pads, as read by read_layout_notes() in main.cpp ----
const DRUM_NAMES = ["Kick", "Rimshot", "Snare", "Clap", "Snare 2", "Tom 1", "Closed Hat", "Tom 2",
  "Pedal Hat", "Tom 3", "Open Hat", "Tom 4", "Tom 5", "Crash", "Tom 6", "Ride"]; // = drumName(), from note 36 on
const drumName = (note) => DRUM_NAMES[note - 36] || "";
const padCount = (item) => (item.rows ?? 4) * (item.cols ?? 4);
// [{note (null = above the MIDI range), name}], from the bottom left, row by row.
function padsOf(item) {
  const first = item.first ?? 36;
  if (item.mode === "scale") {
    const mask = QUANTIZER_SCALES[item.scale ?? 1][1];
    const notes = [];
    for (let note = first; notes.length < padCount(item); ++note) if ((mask >> ((note - first) % 12)) & 1) notes.push(note);
    return notes.map((note) => ({ note: note < 128 ? note : null, name: "" }));
  }
  return Array.from({ length: padCount(item) }, (_, n) => {
    const note = item.notes?.[n] ?? Math.min(first + n, 127);
    return { note, name: item.names?.[n] ?? drumName(note) };
  });
}

// Same style as node-icons.js.
const ICONS = Object.fromEntries(Object.entries({
  alignLeft: '<path d="M12,10 L12,90"/><rect x="26" y="22" width="62" height="20" rx="3"/><rect x="26" y="58" width="36" height="20" rx="3"/>',
  alignCenter: '<path d="M50,8 L50,92"/><rect x="16" y="22" width="68" height="20" rx="3"/><rect x="30" y="58" width="40" height="20" rx="3"/>',
  alignRight: '<path d="M88,10 L88,90"/><rect x="12" y="22" width="62" height="20" rx="3"/><rect x="38" y="58" width="36" height="20" rx="3"/>',
  alignTop: '<path d="M10,12 L90,12"/><rect x="22" y="26" width="20" height="62" rx="3"/><rect x="58" y="26" width="20" height="36" rx="3"/>',
  alignMiddle: '<path d="M8,50 L92,50"/><rect x="22" y="16" width="20" height="68" rx="3"/><rect x="58" y="30" width="20" height="40" rx="3"/>',
  alignBottom: '<path d="M10,88 L90,88"/><rect x="22" y="12" width="20" height="62" rx="3"/><rect x="58" y="38" width="20" height="36" rx="3"/>',
  distributeH: '<path d="M10,12 L10,88 M90,12 L90,88"/><rect x="24" y="30" width="16" height="40" rx="3"/><rect x="60" y="30" width="16" height="40" rx="3"/>',
  distributeV: '<path d="M12,10 L88,10 M12,90 L88,90"/><rect x="30" y="24" width="40" height="16" rx="3"/><rect x="30" y="60" width="40" height="16" rx="3"/>',
  toFront: '<rect x="10" y="10" width="46" height="46" rx="4"/><rect x="36" y="36" width="54" height="54" rx="4" fill="currentColor"/>',
  forward: '<path d="M50,46 L92,67 L50,88 L8,67 Z"/><path d="M32,26 L50,8 L68,26"/>',
  backward: '<path d="M50,12 L92,33 L50,54 L8,33 Z"/><path d="M32,74 L50,92 L68,74"/>',
  toBack: '<path d="M10,10 L64,10 L64,24 M10,10 L10,64 L24,64"/><rect x="36" y="36" width="54" height="54" rx="4"/>',
  undo: '<path d="M34,14 L12,36 L34,58 M12,36 L60,36 A24,24 0 0 1 60,84 L36,84"/>',
  redo: '<path d="M66,14 L88,36 L66,58 M88,36 L40,36 A24,24 0 0 0 40,84 L64,84"/>',
  zoomOut: '<circle cx="42" cy="42" r="30"/><path d="M64,64 L90,90 M28,42 L56,42"/>',
  zoomIn: '<circle cx="42" cy="42" r="30"/><path d="M64,64 L90,90 M28,42 L56,42 M42,28 L42,56"/>',
  fit: '<path d="M10,32 L10,10 L32,10 M68,10 L90,10 L90,32 M90,68 L90,90 L68,90 M32,90 L10,90 L10,68"/><rect x="30" y="34" width="40" height="32" rx="3"/>',
  grid: '<rect x="10" y="10" width="80" height="80" rx="4"/><path d="M37,10 L37,90 M63,10 L63,90 M10,37 L90,37 M10,63 L90,63" stroke-width="5"/>',
  snap: '<path d="M20,12 L20,50 A30,30 0 0 0 80,50 L80,12 M8,30 L32,30 M68,30 L92,30"/>',
  close: '<path d="M20,20 L80,80 M80,20 L20,80"/>',
  save: '<path d="M12,12 L70,12 L88,30 L88,88 L12,88 Z M32,12 L32,36 L62,36 L62,12 M28,88 L28,58 L72,58 L72,88"/>',
  reset: '<path d="M84,50 A34,34 0 1 1 72,24 M76,6 L76,28 L54,28"/>',
  remove: '<path d="M14,24 L86,24 M38,24 L38,10 L62,10 L62,24 M24,24 L30,90 L70,90 L76,24"/>',
  knob: '<path d="M50,8 L50,92" stroke-width="6"/><rect x="24" y="36" width="52" height="24" rx="4" fill="currentColor"/>',
  button: '<rect x="10" y="24" width="80" height="52" rx="10"/><circle cx="50" cy="50" r="9" fill="currentColor"/>',
  updown: '<path d="M24,40 L50,14 L76,40 M24,60 L50,86 L76,60"/>',
  vu: '<path d="M20,90 L20,40 M50,90 L50,14 M80,90 L80,56" stroke-width="16" stroke-dasharray="12 7" stroke-linecap="butt"/>',
  steps: '<path d="M20,12 L20,88 M50,12 L50,88 M80,12 L80,88" stroke-width="6"/><path d="M10,62 L30,62 M40,28 L60,28 M70,48 L90,48" stroke-width="14"/>',
  env: '<path d="M8,88 L32,14 L50,48 L72,48 L92,88"/>',
  label: '<path d="M16,28 L16,14 L84,14 L84,28 M50,14 L50,86 M36,86 L64,86"/>',
  box: '<rect x="10" y="20" width="80" height="60" rx="8"/>',
  keys: '<rect x="10" y="16" width="80" height="68" rx="6"/><path d="M36,56 L36,84 M64,56 L64,84"/><path d="M28,16 H44 V56 H28 Z M56,16 H72 V56 H56 Z" fill="currentColor" stroke="none"/>',
  pads: '<rect x="10" y="10" width="34" height="34" rx="6"/><rect x="56" y="10" width="34" height="34" rx="6"/><rect x="10" y="56" width="34" height="34" rx="6" fill="currentColor"/><rect x="56" y="56" width="34" height="34" rx="6"/>',
  nav: '<path d="M12,50 L84,50 M56,22 L84,50 L56,78"/>',
}).map(([name, body]) => [name,
  `<svg viewBox="0 0 100 100" fill="none" stroke="currentColor" stroke-width="8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${body}</svg>`]));

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

function button(label, onClick, title) {
  const node = el("button", "btn-secondary", label);
  node.type = "button";
  if (title) node.title = title;
  node.addEventListener("click", onClick);
  return node;
}

function iconButton(icon, title, onClick) {
  const node = button("", onClick, title);
  node.classList.add("lcd-layout-icon");
  node.setAttribute("aria-label", title);
  node.innerHTML = ICONS[icon];
  return node;
}

function limitText(text) {
  const encoder = new TextEncoder();
  let chars = Array.from(text);
  while (encoder.encode(chars.join("")).length > MAX_TEXT_BYTES) chars.pop();
  return chars.join("");
}

// Same as lv_color_mix(color, UI_C_GROOVE, 150).
function barColor(hex) {
  const groove = [7, 8, 10];
  const mixed = groove.map((g, n) => Math.round((parseInt(hex.slice(1 + n * 2, 3 + n * 2), 16) * 150 + g * 105) / 255));
  return `rgb(${mixed.join(",")})`;
}

// Same as lv_color_mix(color, black, 110).
const padColor = (hex) => `rgb(${[1, 3, 5].map((n) => Math.round((parseInt(hex.slice(n, n + 2), 16) * 110) / 255)).join(",")})`;

// Moves and shrinks an item so that it lies inside the area, or so that at least a part of it does.
function fitItem(item, area, inside = false) {
  item.w = clamp(Math.round(item.w) || CARD_W, MIN_W, area.w);
  item.h = clamp(Math.round(item.h) || CARD_H, MIN_H, area.h);
  item.x = clamp(Math.round(item.x) || 0, inside ? 0 : MIN_VISIBLE - item.w, area.w - (inside ? item.w : MIN_VISIBLE));
  item.y = clamp(Math.round(item.y) || 0, inside ? 0 : MIN_VISIBLE - item.h, area.h - (inside ? item.h : MIN_VISIBLE));
  return item;
}

const overlaps = (a, b) => a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
const contains = (outer, o) => o.x >= outer.x && o.y >= outer.y && o.x + o.w <= outer.x + outer.w && o.y + o.h <= outer.y + outer.h;

const VIEW_SIZES = { grid: { w: 400, h: 200 }, steps: { w: 400, h: 160, valueFont: 12 }, env: { w: 240, h: 140 } };
const newControlItem = (control, x, y) => ({
  t: control.t, id: control.id, i: control.i, x, y, font: 16,
  ...(VIEW_SIZES[control.t] ? VIEW_SIZES[control.t] : control.t !== "vu" ? { w: CARD_W, h: CARD_H, valueFont: 24 } : control.wide ? { w: 200, h: 40 } : { w: 40, h: 200 }),
});

// The rows the display shows without a layout (no VU meters, sequencers and envelopes there). Rows below the area (the display scrolls there)
// stay in the palette.
function automaticItems(controls, area) {
  const pad = 8;
  const gap = 12;
  const perRow = Math.max(1, Math.floor((area.w - 2 * pad + gap) / (CARD_W + gap)));
  return controls
    .filter((control) => control.t !== "vu" && !isView(control))
    .map((control, n) => newControlItem(control, pad + (n % perRow) * (CARD_W + gap), pad + Math.floor(n / perRow) * (CARD_H + gap)))
    .filter((item) => item.y + item.h <= area.h);
}

let editorOpen = false;

// display: {contentW, contentH, fonts} of the device or null; controls: [{t, id, i, name, raw, value, wide}]
// in display order; pages: [{id, title}]; layout: {w, h, items} or undefined;
// onSave(layout | undefined) stores it (undefined = automatic) and resolves to "" or an error text.
export function openLcdLayoutEditor({ title, pageId, display, controls, pages, layout, onSave }) {
  if (editorOpen) return;

  const fonts = display?.fonts?.length ? display.fonts : DEFAULT_FONTS;
  const controlByKey = new Map(controls.map((control) => [controlKey(control), control]));
  const area = display
    ? { w: display.contentW, h: display.contentH }
    : { ...(KNOWN_DISPLAYS.find((d) => d.w === layout?.w && d.h === layout?.h) || KNOWN_DISPLAYS[0]) };
  const drawnFor = layout && (layout.w !== area.w || layout.h !== area.h) ? layout : null;
  let items = layout
    ? layout.items.filter((item) => !isControl(item) || controlByKey.has(controlKey(item))).map((item) => fitItem({ ...item }, area, Boolean(drawnFor)))
    : automaticItems(controls, area);
  let selection = new Set();
  let editedPad = 0; // in the properties of a pads element
  let grid = 8;
  let zoom = null; // null: fit the page area into the window
  let scale = 1;
  let busy = false;
  const state = () => JSON.stringify([area.w, area.h, items]);
  let savedState = state();
  const history = [savedState]; // snapshots, history[historyIndex] is the current one
  let historyIndex = 0;
  let dragging = false;
  let lastPress = null; // for double clicks: the stage is redrawn on every press, which defeats "dblclick"

  const overlay = el("div", "modal-overlay lcd-layout-overlay");
  const modal = el("div", "modal lcd-layout-modal");
  modal.setAttribute("role", "dialog");
  modal.setAttribute("aria-modal", "true");
  modal.setAttribute("aria-label", "Edit UI Layout");
  overlay.appendChild(modal);

  // ---- Header and toolbar ----
  const header = el("div", "lcd-layout-header");
  header.appendChild(el("h3", "", `UI Layout: ${title}`));
  const closeButton = iconButton("close", "Close (Esc)", () => cancel());
  closeButton.classList.add("lcd-layout-close");
  const areaText = el("span", "lcd-layout-note");
  if (display) {
    header.appendChild(areaText);
  } else {
    const size = el("select");
    size.title = "Display size";
    KNOWN_DISPLAYS.forEach((d, n) => size.add(new Option(d.label, n, false, d.w === area.w && d.h === area.h)));
    size.addEventListener("change", () => {
      area.w = KNOWN_DISPLAYS[size.value].w;
      area.h = KNOWN_DISPLAYS[size.value].h;
      items.forEach((item) => fitItem(item, area, true));
      resizeStage(true);
      render();
    });
    header.append(size, areaText);
  }
  const drawnForNote = el("span", "lcd-layout-warning",
    drawnFor ? `Built for ${drawnFor.w} × ${drawnFor.h}; saving adapts it to this display.` : "");
  header.append(drawnForNote, closeButton);
  modal.appendChild(header);

  const toolbar = el("div", "lcd-layout-toolbar");
  const separator = () => toolbar.appendChild(el("span", "lcd-layout-separator"));
  const undoButton = iconButton("undo", "Undo (Ctrl+Z)", () => stepHistory(-1));
  const redoButton = iconButton("redo", "Redo (Ctrl+Y)", () => stepHistory(1));
  toolbar.append(undoButton, redoButton);
  separator();
  const checkbox = (icon, label, checked, onChange) => {
    const wrap = el("label", "lcd-layout-check");
    wrap.insertAdjacentHTML("beforeend", ICONS[icon]);
    const input = el("input");
    input.type = "checkbox";
    input.checked = checked;
    input.addEventListener("change", onChange);
    wrap.prepend(input);
    wrap.append(label);
    toolbar.appendChild(wrap);
    return input;
  };
  const showGrid = checkbox("grid", "Grid", true, () => resizeStage());
  const snapInput = checkbox("snap", "Snap", true, () => {});
  const gridSelect = el("select");
  gridSelect.title = "Grid size";
  GRID_SIZES.forEach((size) => gridSelect.add(new Option(`${size} px`, size, false, size === grid)));
  gridSelect.addEventListener("change", () => {
    grid = Number(gridSelect.value);
    resizeStage();
  });
  toolbar.appendChild(gridSelect);
  separator();
  const arrangeButtons = [
    ["alignLeft", "Align left edges", 1, (item, box) => { item.x = box.x; }],
    ["alignCenter", "Align horizontal centers", 1, (item, box) => { item.x = Math.round(box.x + (box.w - item.w) / 2); }],
    ["alignRight", "Align right edges", 1, (item, box) => { item.x = box.x + box.w - item.w; }],
    ["alignTop", "Align top edges", 1, (item, box) => { item.y = box.y; }],
    ["alignMiddle", "Align vertical centers", 1, (item, box) => { item.y = Math.round(box.y + (box.h - item.h) / 2); }],
    ["alignBottom", "Align bottom edges", 1, (item, box) => { item.y = box.y + box.h - item.h; }],
  ].map(([icon, hint, min, apply]) => {
    const node = iconButton(icon, hint, () => {
      const chosen = selected();
      // One element aligns to the page, several to each other.
      const box = chosen.length > 1 ? boundsOf(chosen) : { x: 0, y: 0, w: area.w, h: area.h };
      chosen.forEach((item) => { apply(item, box); fitItem(item, area); });
      render();
    });
    toolbar.appendChild(node);
    return { node, min };
  });
  [
    ["distributeH", "Equal horizontal gaps between the selected elements", "x", "w"],
    ["distributeV", "Equal vertical gaps between the selected elements", "y", "h"],
  ].forEach(([icon, hint, pos, size]) => {
    const node = iconButton(icon, hint, () => distribute(pos, size));
    toolbar.appendChild(node);
    arrangeButtons.push({ node, min: 3 });
  });
  separator();
  [
    ["toFront", "Bring to front (Ctrl+Shift+Up)", true, true],
    ["forward", "Bring forward, over the next overlapping element (Ctrl+Up)", true, false],
    ["backward", "Send backward, under the next overlapping element (Ctrl+Down)", false, false],
    ["toBack", "Send to back (Ctrl+Shift+Down)", false, true],
  ].forEach(([icon, hint, up, all]) => {
    const node = iconButton(icon, hint, () => changeLayer(up, all));
    toolbar.appendChild(node);
    arrangeButtons.push({ node, min: 1 });
  });
  separator();
  const zoomText = el("span", "lcd-layout-zoom");
  toolbar.append(
    iconButton("zoomOut", "Zoom out (Ctrl+mouse wheel)", () => setZoom(scale / 1.25)),
    zoomText,
    iconButton("zoomIn", "Zoom in (Ctrl+mouse wheel)", () => setZoom(scale * 1.25)),
    iconButton("fit", "Fit the page into the window", () => setZoom(null)),
  );
  modal.appendChild(toolbar);

  // ---- Palette | page area | properties ----
  const body = el("div", "lcd-layout-body");
  const palette = el("div", "lcd-layout-palette lcd-layout-panel");
  const tree = el("div", "lcd-layout-tree lcd-layout-panel");
  const side = el("div", "lcd-layout-side");
  side.append(palette, tree);
  const viewport = el("div", "lcd-layout-viewport");
  const stageBox = el("div", "lcd-layout-stage-box");
  const stage = el("div", "lcd-layout-stage");
  stageBox.appendChild(stage);
  viewport.appendChild(stageBox);
  const properties = el("div", "lcd-layout-properties lcd-layout-panel");
  body.append(side, viewport, properties);
  modal.appendChild(body);

  // ---- Footer ----
  const footer = el("div", "modal-actions lcd-layout-footer");
  const message = el("span", "lcd-layout-message");
  const resetButton = button("Reset to automatic", () => {
    if (confirm("Remove this page's layout? The display then arranges the controls automatically.")) store(undefined);
  });
  const saveButton = button("Save", () => store({ w: area.w, h: area.h, items: items.map((item) => ({ ...item })) }));
  saveButton.className = "";
  resetButton.insertAdjacentHTML("afterbegin", ICONS.reset);
  saveButton.insertAdjacentHTML("afterbegin", ICONS.save);
  footer.append(resetButton, message, saveButton);
  modal.appendChild(footer);

  async function store(value) {
    if (busy) return;
    busy = true;
    message.textContent = "";
    [resetButton, saveButton].forEach((node) => { node.disabled = true; });
    const stored = state();
    const error = await onSave(value);
    busy = false;
    [resetButton, saveButton].forEach((node) => { node.disabled = false; });
    message.classList.toggle("lcd-layout-warning", Boolean(error));
    message.textContent = error || (value ? "Saved" : "Reset to automatic");
    if (error) return;
    drawnForNote.textContent = "";
    if (value) {
      savedState = stored;
      return;
    }
    items = automaticItems(controls, area);
    selection = new Set();
    savedState = state();
    render();
    message.textContent = "Reset to automatic";
  }

  // ---- Undo ----
  // Records the current state as one undo step if it differs from the last one.
  function commit() {
    if (dragging) return;
    const current = state();
    if (current !== history[historyIndex]) {
      history.splice(historyIndex + 1);
      history.push(current);
      if (history.length > MAX_UNDO + 1) history.shift();
      historyIndex = history.length - 1;
      if (!busy) message.textContent = "";
    }
    undoButton.disabled = historyIndex === 0;
    redoButton.disabled = historyIndex === history.length - 1;
  }

  function stepHistory(direction) {
    if (dragging) return;
    commit();
    if (!history[historyIndex + direction]) return;
    historyIndex += direction;
    const chosen = items.map((item) => selection.has(item));
    const texts = new Set(selected().map((item) => JSON.stringify(item)));
    const count = items.length;
    [area.w, area.h, items] = JSON.parse(history[historyIndex]);
    // The selected elements themselves (another layer), or those now in their place (moved, changed).
    const same = items.filter((item) => texts.has(JSON.stringify(item)));
    selection = new Set(same.length === texts.size ? same : items.length === count ? items.filter((_, n) => chosen[n]) : []);
    message.textContent = "";
    render();
  }

  function cancel() {
    if (busy) return;
    if (state() !== savedState && !confirm("Discard the layout changes?")) return;
    close();
  }

  // ---- Model helpers ----
  function selected() {
    return items.filter((item) => selection.has(item));
  }

  function boundsOf(list) {
    const x = Math.min(...list.map((item) => item.x));
    const y = Math.min(...list.map((item) => item.y));
    return {
      x, y,
      w: Math.max(...list.map((item) => item.x + item.w)) - x,
      h: Math.max(...list.map((item) => item.y + item.h)) - y,
    };
  }

  function distribute(pos, size) {
    const chosen = selected().sort((a, b) => a[pos] - b[pos]);
    const last = chosen[chosen.length - 1];
    const span = last[pos] + last[size] - chosen[0][pos];
    const gap = (span - chosen.reduce((sum, item) => sum + item[size], 0)) / (chosen.length - 1);
    let next = chosen[0][pos];
    chosen.forEach((item) => {
      item[pos] = Math.round(next);
      next += item[size] + gap;
      fitItem(item, area);
    });
    render();
  }

  // Moves all of `list` by the same distance, as long as a part of each stays on the page.
  function moveItems(list, origins, dx, dy) {
    const limit = (delta, pos, size) => clamp(delta,
      Math.max(...origins.map((o) => MIN_VISIBLE - o[pos] - o[size])),
      Math.min(...origins.map((o) => area[size] - MIN_VISIBLE - o[pos])));
    const mx = limit(dx, "x", "w");
    const my = limit(dy, "y", "h");
    list.forEach((item, n) => {
      item.x = origins[n].x + mx;
      item.y = origins[n].y + my;
    });
  }

  const snap = (value) => (snapInput.checked ? Math.round(value / grid) * grid : Math.round(value));

  // Like snap(), but the page edges (`stops`) win over the grid.
  const snapTo = (value, stops) => (snapInput.checked && stops.find((stop) => Math.abs(value - stop) <= EDGE_SNAP / scale)) ?? snap(value);

  // The order of `items` is the drawing order. up: towards the front; all: as far as possible,
  // otherwise only past the next element that overlaps a selected one. The selected elements keep
  // their order among each other.
  function changeLayer(up, all) {
    const order = up ? [...items] : [...items].reverse();
    let target = order.length - 1;
    if (!all) {
      target = order.findIndex((item, n) => !selection.has(item)
        && order.slice(0, n).some((other) => selection.has(other) && overlaps(other, item)));
      if (target < 0) return;
    }
    const movers = order.filter((item, n) => n <= target && selection.has(item));
    const rest = order.slice(0, target + 1).filter((item) => !selection.has(item));
    items = [...rest, ...movers, ...order.slice(target + 1)];
    if (!up) items.reverse();
    render();
  }

  function freeSpot(w, h) {
    for (let y = 8; y + h <= area.h; y += 8) {
      for (let x = 8; x + w <= area.w; x += 8) {
        if (!items.some((o) => x < o.x + o.w && o.x < x + w && y < o.y + o.h && o.y < y + h)) return { x, y };
      }
    }
    return { x: 8, y: 8 };
  }

  // point: page area pixels to centre the new element on; without it the first free spot.
  function place(create, point) {
    if (items.length >= MAX_ITEMS) return;
    const item = create();
    if (isView(item) && items.filter(isView).length >= MAX_VIEWS) return;
    if (isNotes(item) && items.filter(isNotes).length >= MAX_NOTES) return;
    const spot = point ? { x: snap(point.x - item.w / 2), y: snap(point.y - item.h / 2) } : freeSpot(item.w, item.h);
    Object.assign(item, spot);
    fitItem(item, area);
    if (item.t === "box") items.unshift(item); // behind the controls it groups
    else items.push(item);
    selection = new Set([item]);
    render();
  }

  // ---- Palette ----
  function paletteEntry(label, icon, create, placedItem) {
    const node = el("button", "lcd-layout-entry");
    node.type = "button";
    const iconNode = el("span", "lcd-layout-entry-icon");
    iconNode.innerHTML = ICONS[icon];
    node.append(iconNode, el("span", "lcd-layout-entry-name", label));
    if (placedItem) {
      node.classList.add("placed");
      node.title = "Already placed - click to select it";
      node.addEventListener("click", () => {
        selection = new Set([placedItem]);
        render();
      });
      return node;
    }
    node.title = "Click or drag onto the page";
    node.disabled = items.length >= MAX_ITEMS;
    node.addEventListener("click", () => place(create));
    node.addEventListener("pointerdown", (event) => {
      if (event.button !== 0) return;
      let ghost = null;
      const move = (e) => {
        if (!ghost && Math.hypot(e.clientX - event.clientX, e.clientY - event.clientY) < 5) return;
        if (!ghost) {
          ghost = el("div", "lcd-layout-ghost", label);
          overlay.appendChild(ghost);
        }
        ghost.style.left = `${e.clientX}px`;
        ghost.style.top = `${e.clientY}px`;
      };
      const finish = (e) => {
        window.removeEventListener("pointermove", move);
        window.removeEventListener("pointerup", finish);
        window.removeEventListener("pointercancel", finish);
        if (ghost) ghost.remove();
        if (!ghost || e.type === "pointercancel") return;
        const rect = stage.getBoundingClientRect();
        if (e.clientX < rect.left || e.clientX > rect.right || e.clientY < rect.top || e.clientY > rect.bottom) return;
        place(create, { x: (e.clientX - rect.left) / scale, y: (e.clientY - rect.top) / scale });
      };
      window.addEventListener("pointermove", move);
      window.addEventListener("pointerup", finish);
      window.addEventListener("pointercancel", finish);
    });
    return node;
  }

  function renderPalette() {
    const scroll = palette.scrollTop;
    palette.replaceChildren(el("h4", "", "Controls"));
    const placed = new Map(items.filter(isControl).map((item) => [controlKey(item), item]));
    controls.forEach((control) => {
      palette.appendChild(paletteEntry(control.name, control.t,
        () => newControlItem(control, 0, 0), placed.get(controlKey(control))));
    });
    if (controls.length === 0) palette.appendChild(el("p", "lcd-layout-note", "This page has no widgets that the display can show."));
    palette.append(
      el("h4", "", "Elements"),
      paletteEntry("Label", "label", () => ({ t: "label", text: "Label", w: 120, h: 32, font: 18, align: "left" })),
      paletteEntry("Navigation Button", "nav", () => {
        const target = pages.find((page) => page.id !== pageId) || pages[0];
        return { t: "nav", text: limitText(target.title), target: target.id, w: CARD_W, h: 48, font: 16 };
      }),
      paletteEntry("Box", "box", () => ({ t: "box", w: 240, h: 160 })),
      paletteEntry("Keyboard", "keys", () => ({ t: "keys", w: 560, h: 200, font: 16, first: 48, oct: 2, ch: 1 })),
      paletteEntry("Pads", "pads", () => ({ t: "pads", w: 400, h: 280, font: 16, rows: 4, cols: 4, mode: "drums", first: 36, ch: 1 })),
    );
    if (items.length >= MAX_ITEMS) palette.appendChild(el("p", "lcd-layout-note", `Limit of ${MAX_ITEMS} elements reached.`));
    if (items.filter(isView).length >= MAX_VIEWS) {
      palette.appendChild(el("p", "lcd-layout-note", `Limit of ${MAX_VIEWS} sequencers and envelopes reached.`));
    }
    if (items.filter(isNotes).length >= MAX_NOTES) {
      palette.appendChild(el("p", "lcd-layout-note", `Limit of ${MAX_NOTES} keyboards and pads reached.`));
    }
    palette.scrollTop = scroll;
  }

  // ---- Element tree ----
  // A box together with everything that lies completely on it.
  const withContents = (item) => [item, ...items.slice(items.indexOf(item) + 1).filter((o) => contains(item, o))];

  // All elements, the front one first; those lying on a box are listed below it. The nesting
  // only shows where the elements are, the layout itself has no groups.
  function renderTree() {
    const scroll = tree.scrollTop;
    const children = new Map([[null, []]]);
    items.forEach((item, n) => {
      const parent = items.slice(0, n).reverse().find((o) => o.t === "box" && contains(o, item)) || null;
      children.get(parent).unshift(item);
      if (item.t === "box") children.set(item, []);
    });
    const rows = [];
    const add = (item, depth) => {
      const name = isControl(item) ? controlByKey.get(controlKey(item)).name : { box: "Box", keys: "Keyboard", pads: "Pads" }[item.t] || item.text || "(no text)";
      const node = el("button", "lcd-layout-entry");
      node.type = "button";
      node.title = `Layer ${items.indexOf(item) + 1} - click selects, Shift-click adds${item.t === "box" ? ", double click selects its contents too" : ""}`;
      node.classList.toggle("selected", selection.has(item));
      node.style.marginLeft = `${Math.min(depth, 6) * 0.9}rem`;
      const iconNode = el("span", "lcd-layout-entry-icon");
      if (item.t === "box") { // a sample of the box, to tell several apart
        iconNode.classList.add("lcd-layout-swatch");
        iconNode.style.background = item.fill === false ? "none" : item.color || THEME.card;
        iconNode.style.borderColor = item.borderColor || "#64748b";
      } else {
        iconNode.innerHTML = ICONS[item.t];
      }
      node.append(iconNode, el("span", "lcd-layout-entry-name", name));
      node.addEventListener("click", (event) => {
        if (event.shiftKey) {
          if (!selection.delete(item)) selection.add(item);
        } else {
          selection = new Set(event.detail > 1 && item.t === "box" ? withContents(item) : [item]);
        }
        render();
      });
      const mark = el("div", "lcd-layout-hover");
      Object.assign(mark.style, { left: `${item.x}px`, top: `${item.y}px`, width: `${item.w}px`, height: `${item.h}px` });
      node.addEventListener("pointerenter", () => stage.appendChild(mark));
      node.addEventListener("pointerleave", () => mark.remove());
      rows.push(node);
      (children.get(item) || []).forEach((child) => add(child, depth + 1));
    };
    children.get(null).forEach((item) => add(item, 0));
    if (rows.length === 0) rows.push(el("p", "lcd-layout-note", "Nothing placed yet."));
    tree.replaceChildren(el("h4", "", "Layers"), ...rows);
    tree.scrollTop = scroll;
    // Scrolled by hand: scrollIntoView() would hide the row below the sticky heading.
    const row = rows.find((node) => node.classList.contains("selected"));
    if (row) {
      const top = row.offsetTop - tree.firstChild.offsetHeight - 4;
      tree.scrollTop = clamp(tree.scrollTop, row.offsetTop + row.offsetHeight + 4 - tree.clientHeight, top);
    }
  }

  // ---- Page area ----
  function textLine(text, size, x, y, w, align, color) {
    const node = el("div", "lcd-layout-text", text);
    Object.assign(node.style, {
      left: `${x}px`, top: `${y}px`, width: `${w}px`, height: `${lineHeight(size)}px`,
      lineHeight: `${lineHeight(size)}px`, fontSize: `${size}px`, textAlign: align, color,
    });
    return node;
  }

  function box(parent, x, y, w, h, background, radius = 0) {
    const node = el("div", "lcd-layout-shape");
    Object.assign(node.style, { left: `${x}px`, top: `${y}px`, width: `${w}px`, height: `${h}px`, background, borderRadius: `${radius}px` });
    parent.appendChild(node);
    return node;
  }

  // Like ui_travel_area(): from..to along the travel (left to right or bottom to top), offset and
  // size across it.
  function travelBox(node, r, from, to, offset, size, color, radius) {
    if (r.h > r.w) box(node, r.x + offset, r.y + r.h - 1 - to, size, to - from + 1, color, radius);
    else box(node, r.x + from, r.y + offset, to - from + 1, size, color, radius);
  }

  // UiFader::draw()
  function renderFader(node, r, raw, color) {
    const length = Math.max(r.w, r.h);
    const across = Math.min(r.w, r.h);
    const cap = Math.min(32, across - 4);
    const pad = 9;
    const travel = length - 1 - 2 * pad;
    const at = pad + Math.trunc((travel * raw) / 127);
    const capStart = Math.trunc((across - cap) / 2);
    const middle = Math.trunc((across - 6) / 2);
    if (across >= cap + 14 && length >= 60) {
      for (let i = 0; i <= 10; i += 1) {
        const mark = pad + Math.trunc((travel * i) / 10);
        travelBox(node, r, mark, mark, capStart - 7, 5, THEME.dim);
        travelBox(node, r, mark, mark, Math.trunc((across + cap) / 2) + 2, 5, THEME.dim);
      }
    }
    travelBox(node, r, 0, length - 1, middle, 6, THEME.groove, 3);
    travelBox(node, r, 1, at, middle + 1, 4, color, 2);
    travelBox(node, r, at - 8, at + 7, capStart, cap, "#000", 3);
    travelBox(node, r, at - 7, at + 6, capStart + 1, cap - 2, THEME.cap, 2);
    travelBox(node, r, at - 1, at, capStart + 2, cap - 4, THEME.card);
  }

  // UiVuMeter::draw() with an example level
  function renderVuMeter(node, r) {
    const length = Math.max(r.w, r.h);
    const segments = clamp(Math.trunc(length / 8), 3, 48);
    for (let i = 0; i < segments; i += 1) {
      const top = (48 * (i + 1 - segments)) / segments;
      const [lit, dark] = top > -3 ? ["#ff3b30", "#280907"] : top > -12 ? ["#ffc21a", "#281e04"] : ["#2ee66b", "#072410"];
      travelBox(node, r, Math.trunc((i * length) / segments) + 1, Math.trunc(((i + 1) * length) / segments) - 2,
        2, Math.min(r.w, r.h) - 4, i < segments * 0.8 ? lit : dark, 1);
    }
  }

  // The renderers below mirror WidgetViewCard.h.
  const split = (length, part, parts) => Math.trunc((length * part) / parts);
  const neutral = (step) => (Math.trunc(step / 4) % 2 ? "#262c35" : "#1a1f26");

  function renderGrid(node, r, { steps, tracks, active, volts }, item, color) {
    const example = item.playhead !== false ? 1 : -1; // the step marked as playing
    for (let cell = 0; cell < steps * tracks; cell += 1) {
      const step = cell % steps;
      const track = Math.trunc(cell / steps);
      let x = r.x + split(r.w, step, steps);
      let y = r.y + split(r.h, track, tracks);
      let w = r.x + split(r.w, step + 1, steps) - 1 - x;
      let h = r.y + split(r.h, track + 1, tracks) - 1 - y;
      if (step === example) {
        box(node, x, y, w, h, THEME.play, 3);
        x += 2; y += 2; w -= 4; h -= 4;
      }
      box(node, x, y, w, h, active[cell] ? `color-mix(in srgb, ${color} 24%, ${neutral(step)})` : neutral(step), 2);
      if (!active[cell]) continue;
      const fill = Math.max(2, Math.trunc((h * volts[cell]) / 10));
      box(node, x, y + h - fill, w, fill, color, 2);
    }
  }

  const measure = document.createElement("canvas").getContext("2d");
  function fitsColumn(text, size, width) {
    measure.font = `${size}px ${getComputedStyle(stage).fontFamily}`;
    return measure.measureText(text).width <= width;
  }

  function renderSteps(node, r, { steps, volts, notes, pitchWired, skipped, wired }, item, color, textColor) {
    const example = item.playhead !== false ? 1 : -1;
    const line = lineHeight(item.valueFont);
    const column = Math.trunc(r.w / steps);
    const showNote = item.showValue !== false && fitsColumn(pitchWired ? "+60" : "C#4", item.valueFont, column) && r.h - line >= 40;
    const showVolts = showNote && !pitchWired && fitsColumn("10.00", item.valueFont, column) && r.h - 2 * line >= 40;
    const track = r.h - line * (Number(showNote) + Number(showVolts));
    for (let step = 0; step < steps; step += 1) {
      const x = r.x + split(r.w, step, steps);
      const w = r.x + split(r.w, step + 1, steps) - 1 - x;
      const middle = x + Math.trunc(w / 2);
      if (step === example) {
        box(node, x, r.y, w, track, THEME.play, 3);
        box(node, x + 2, r.y + 2, w - 4, track - 4, neutral(step), 2);
      } else {
        box(node, x, r.y, w, track, neutral(step), 3);
      }
      box(node, middle - 3, r.y + 4, 6, track - 8, THEME.groove, 3);
      const cap = Math.min(32, w - 6);
      const base = wired[step] ? THEME.muted : color;
      box(node, middle - Math.trunc(cap / 2), r.y + track - 16 - Math.round(((track - 20) * volts[step]) / 10), cap, 12,
        skipped[step] ? `color-mix(in srgb, ${base} 35%, ${neutral(step)})` : base, 2);
      if (showVolts) node.appendChild(textLine(volts[step].toFixed(2), item.valueFont, x - 4, r.y + track, w + 8, "center", skipped[step] ? THEME.muted : textColor));
      if (showNote) {
        node.appendChild(textLine(notes[step], item.valueFont, x - 4, r.y + track + (showVolts ? line : 0), w + 8, "center",
          skipped[step] || showVolts ? THEME.muted : textColor));
      }
    }
  }

  function renderEnvelope(node, r, { start, times, levels, wired }, color, live) {
    const pad = 9;
    const plateau = 0.082;
    const segment = (1 - plateau) / times.length;
    const at = (x, level) => [r.x + pad + (r.w - 1 - 2 * pad) * x, r.y + r.h - 1 - pad - (r.h - 1 - 2 * pad) * clamp(level, 0, 1)];
    const last = times.length - 1;
    const points = [];
    let x = 0;
    times.forEach((time, i) => {
      if (i === last) x += plateau;
      x += clamp(time, 0, 1) * segment;
      points.push(at(x, levels[i]));
    });
    const hold = at(x - clamp(times[last], 0, 1) * segment, levels[last - 1]);
    box(node, r.x, r.y, r.w, r.h, THEME.groove, 3);
    [1, 2, 3].forEach((i) => box(node, r.x + pad, r.y + pad + Math.trunc(((r.h - 1 - 2 * pad) * i) / 4), r.w - 2 * pad, 1, THEME.line));
    const line = (list, opacity = 1) => `<polyline points="${list.map((p) => p.join(",")).join(" ")}" stroke-opacity="${opacity}"/>`;
    node.insertAdjacentHTML("beforeend", `<svg class="lcd-layout-shape" style="width:${r.x + r.w}px;height:${r.y + r.h}px" fill="none" stroke-width="3" stroke-linecap="round" stroke-linejoin="round">${
      line([at(0, start), ...points.slice(0, last)])}${line([points[last - 1], hold], 0.47)}${line([hold, points[last]])}</svg>`);
    node.lastElementChild.style.stroke = color;
    points.forEach(([px, py], i) => {
      const dot = (radius, fill) => box(node, px - radius, py - radius, radius * 2 + 1, radius * 2 + 1, fill, radius + 1);
      if (wired[i]) dot(3, THEME.muted);
      else {
        dot(8, color);
        dot(5, THEME.text);
      }
    });
    if (live) { // example: a note in its decay
      const px = Math.trunc((points[0][0] + points[1][0]) / 2);
      const py = Math.trunc((points[0][1] + points[1][1]) / 2);
      box(node, px - 6, py - 6, 13, 13, THEME.groove, 7);
      box(node, px - 4, py - 4, 9, 9, THEME.play, 5);
    }
  }

  // Same measures as ui_layout_card().
  function renderControl(node, item, color) {
    const control = controlByKey.get(controlKey(item));
    const inner = item.w - 4;
    const nameHeight = lineHeight(item.font);
    const valueHeight = lineHeight(item.valueFont);
    const showValue = item.showValue !== false;
    let y = 2;
    let height = item.h - 4;
    const edgeLine = (text, size, top) => {
      height -= lineHeight(size);
      node.appendChild(textLine(text, size, 2, top ? y : y + height, inner, "center", color));
      if (top) y += lineHeight(size);
    };
    if (item.name !== "none" && height - nameHeight >= 12) edgeLine(control.name, item.font, item.name === "top");
    const fader = item.t === "knob" && item.look === "fader";
    if (fader && showValue && height - valueHeight >= 24) edgeLine(control.value, item.valueFont, !item.name);
    const valueY = y + Math.trunc((height - valueHeight) / 2);
    const area = { x: 2, y, w: inner, h: height };
    const vertical = height > inner;
    if (fader) {
      renderFader(node, area, control.raw, item.color || THEME.accent);
    } else if (item.t === "vu") {
      renderVuMeter(node, area);
    } else if (item.t === "grid") {
      renderGrid(node, area, control, item, item.color || THEME.view);
    } else if (item.t === "steps") {
      renderSteps(node, area, control, item, item.color || THEME.view, color);
    } else if (item.t === "env") {
      renderEnvelope(node, area, control, item.color || THEME.view, item.playhead !== false);
    } else if (item.t === "updown") {
      const length = Math.max(inner, height);
      const size = showValue ? Math.min(64, Math.trunc(length / 4)) : Math.trunc((length - 2) / 2);
      [false, true].forEach((end) => {
        const offset = end ? length - size : 0;
        const [bx, by, bw, bh] = vertical ? [2, y + offset, inner, size] : [2 + offset, y, size, height];
        box(node, bx, by, bw, bh, item.color || THEME.button, 6).classList.add("lcd-layout-raised");
        const arrow = textLine("", item.font, bx, by + Math.trunc((bh - nameHeight) / 2), bw, "center", color);
        const path = (vertical ? !end : end) ? "M20,66 L50,36 L80,66" : "M20,36 L50,66 L80,36";
        arrow.innerHTML = `<svg viewBox="0 0 100 100" width="${item.font}" height="${item.font}" fill="none" stroke="currentColor" stroke-width="14"><path d="${path}"/></svg>`;
        node.appendChild(arrow);
      });
      if (showValue) {
        node.appendChild(vertical ? textLine(control.value, item.valueFont, 2, valueY, inner, "center", color)
          : textLine(control.value, item.valueFont, 2 + size, valueY, inner - 2 * size, "center", color));
      }
    } else if (item.t === "button") {
      box(node, 2, y, inner, height, item.color || THEME.button, 6).classList.add("lcd-layout-raised");
      if (showValue) node.appendChild(textLine(control.value, item.valueFont, 2, valueY, inner, "center", color));
    } else {
      box(node, 2, y, inner, height, THEME.groove, 2);
      const fill = control.raw / 127;
      const bar = barColor(item.color || THEME.accent);
      if (vertical) box(node, 2, y + height * (1 - fill), inner, height * fill, bar, 2);
      else box(node, 2, y, inner * fill, height, bar, 2);
      if (showValue && vertical) {
        node.appendChild(textLine(control.value, item.valueFont, 2, valueY, inner, "center", color));
      } else if (showValue) {
        const half = Math.trunc((inner - 10) / 2);
        node.append(
          textLine(String(control.raw), item.valueFont, 7, valueY, half, "left", color),
          textLine(control.value, item.valueFont, 2 + inner - 5 - half, valueY, half, "right", color),
        );
      }
    }
  }

  // NoteSurfaceView::drawKeys(), NoteSurface::key()
  function renderKeys(node, item) {
    const octaves = item.oct ?? 2, whites = octaves * 7, first = Math.floor((item.first ?? 48) / 12) * 12;
    const at = (part) => Math.trunc((item.w * part) / whites);
    node.style.background = THEME.groove;
    for (let n = 0; n < whites; ++n) {
      box(node, at(n), 0, at(n + 1) - 1 - at(n), item.h, "#e2e4e8");
      const note = first + (n / 7) * 12;
      if (n % 7 !== 0 || note > 127) continue;
      const line = textLine(noteLabel(note), item.font, at(n), item.h - 6 - lineHeight(item.font), at(n + 1) - 1 - at(n), "center", "#3a4049");
      node.appendChild(line);
    }
    const half = Math.trunc((item.w * 3) / (whites * 10));
    for (let n = 1; n < whites; ++n) if (![0, 3].includes(n % 7)) box(node, at(n) - half, 0, 2 * half, Math.trunc((item.h * 62) / 100) + 1, "#15181c");
  }

  // NoteSurfaceView::drawPads()
  function renderPads(node, item, textColor) {
    const rows = item.rows ?? 4, cols = item.cols ?? 4;
    padsOf(item).forEach(({ note, name }, n) => {
      const col = n % cols, row = rows - 1 - Math.floor(n / cols);
      const x = Math.trunc((item.w * col) / cols) + 3, y = Math.trunc((item.h * row) / rows) + 3;
      const w = Math.trunc((item.w * (col + 1)) / cols) - 3 - x, h = Math.trunc((item.h * (row + 1)) / rows) - 3 - y;
      const pad = box(node, x, y, w, h, item.color ? padColor(item.color) : THEME.button, 6);
      pad.style.boxShadow = "inset 0 0 0 1px #434a55";
      const text = name || (note === null ? "-" : noteLabel(note));
      const size = [item.font, ...fonts.filter((f) => f < item.font).sort((a, b) => b - a)].find((f, i, all) => i === all.length - 1 || fitsColumn(text, f, w - 4));
      node.appendChild(textLine(text, size, x, y + Math.trunc((h - lineHeight(size)) / 2), w, "center", textColor));
    });
  }

  function renderItem(item) {
    const node = el("div", `lcd-layout-item lcd-layout-${isControl(item) ? "card" : item.t}`);
    Object.assign(node.style, { left: `${item.x}px`, top: `${item.y}px`, width: `${item.w}px`, height: `${item.h}px` });
    const color = item.textColor || THEME.text;
    if (isControl(item)) {
      node.classList.toggle("plain", item.background === false);
      renderControl(node, item, color);
    } else if (item.t === "box") {
      Object.assign(node.style, {
        background: item.fill === false ? "none" : item.color || THEME.card,
        border: `${item.border ?? 1}px solid ${item.borderColor || THEME.line}`,
        borderRadius: `${item.radius ?? 4}px`,
      });
    } else if (item.t === "keys") {
      renderKeys(node, item);
    } else if (item.t === "pads") {
      renderPads(node, item, color);
    } else {
      const y = Math.trunc((item.h - lineHeight(item.font)) / 2);
      if (item.t === "nav") {
        node.style.background = item.color || THEME.button;
        node.classList.toggle("target-missing", !pages.some((page) => page.id === item.target));
      }
      node.appendChild(textLine(item.text, item.font, 0, y, item.w, item.t === "nav" ? "center" : item.align || "left", color));
    }
    node.addEventListener("pointerdown", (event) => startDrag(event, item, false));
    return node;
  }

  // Outline and size handle of a selected element, in front of everything: it may be covered.
  function renderSelection(item) {
    const node = el("div", "lcd-layout-selection");
    Object.assign(node.style, { left: `${item.x}px`, top: `${item.y}px`, width: `${item.w}px`, height: `${item.h}px` });
    const handle = el("div", "lcd-layout-handle");
    handle.addEventListener("pointerdown", (event) => startDrag(event, item, true));
    node.appendChild(handle);
    return node;
  }

  function pagePoint(event) {
    const rect = stage.getBoundingClientRect();
    return { x: (event.clientX - rect.left) / scale, y: (event.clientY - rect.top) / scale };
  }

  function startDrag(event, item, resize) {
    if (event.button !== 0) return;
    event.preventDefault();
    event.stopPropagation();
    if (document.activeElement instanceof HTMLElement) document.activeElement.blur();
    let below = null; // Alt+click: selected on release, so that Alt+drag moves a covered element
    if (event.altKey && !resize) {
      const point = pagePoint(event);
      const hits = items.filter((o) => overlaps(o, { ...point, w: 0, h: 0 })).reverse();
      const current = hits.findIndex((o) => selection.has(o));
      if (current >= 0) below = hits[(current + 1) % hits.length];
      item = hits[Math.max(current, 0)] || item;
    }
    const again = lastPress?.item === item && event.timeStamp - lastPress.time < DOUBLE_CLICK_MS
      && Math.hypot(event.clientX - lastPress.x, event.clientY - lastPress.y) < 5;
    lastPress = again || resize || event.shiftKey || event.altKey ? null
      : { item, time: event.timeStamp, x: event.clientX, y: event.clientY };
    if (again && item.t === "box" && !resize && !event.shiftKey && !event.altKey) {
      selection = new Set(withContents(item));
    }
    if (event.shiftKey && !resize) {
      if (selection.has(item)) selection.delete(item);
      else selection.add(item);
      render();
      return;
    }
    if (!selection.has(item)) selection = new Set([item]);
    render();
    const list = selected();
    const origins = list.map((o) => ({ ...o }));
    const start = { ...item };
    let moved = false;
    dragging = true;
    const move = (e) => {
      const dx = (e.clientX - event.clientX) / scale;
      const dy = (e.clientY - event.clientY) / scale;
      if (resize) {
        item.w = clamp(snapTo(start.x + start.w + dx, [area.w]) - start.x, Math.max(MIN_W, MIN_VISIBLE - start.x), area.w);
        item.h = clamp(snapTo(start.y + start.h + dy, [area.h]) - start.y, Math.max(MIN_H, MIN_VISIBLE - start.y), area.h);
      } else {
        if (Math.hypot(dx, dy) * scale < 3 && !moved) return;
        moved = true;
        moveItems(list, origins, snapTo(start.x + dx, [0, area.w - item.w]) - start.x, snapTo(start.y + dy, [0, area.h - item.h]) - start.y);
      }
      renderStage();
      renderProperties();
    };
    const finish = () => {
      window.removeEventListener("pointermove", move);
      window.removeEventListener("pointerup", finish);
      window.removeEventListener("pointercancel", finish);
      dragging = false;
      if (moved) lastPress = null;
      else if (below) selection = new Set([below]);
      render();
    };
    window.addEventListener("pointermove", move);
    window.addEventListener("pointerup", finish);
    window.addEventListener("pointercancel", finish);
  }

  // Dragging on the empty area selects everything the frame touches; a click only deselects.
  function startMarquee(event) {
    const start = pagePoint(event);
    const base = event.shiftKey ? [...selection] : [];
    selection = new Set(base);
    render();
    const frame = el("div", "lcd-layout-marquee");
    let moved = false;
    dragging = true;
    const move = (e) => {
      if (!moved && Math.hypot(e.clientX - event.clientX, e.clientY - event.clientY) < 3) return;
      moved = true;
      const end = pagePoint(e);
      const r = { x: Math.min(start.x, end.x), y: Math.min(start.y, end.y), w: Math.abs(end.x - start.x), h: Math.abs(end.y - start.y) };
      selection = new Set([...base, ...items.filter((item) => overlaps(item, r))]);
      renderStage();
      renderProperties();
      Object.assign(frame.style, { left: `${r.x}px`, top: `${r.y}px`, width: `${r.w}px`, height: `${r.h}px` });
      stage.appendChild(frame);
    };
    const finish = () => {
      window.removeEventListener("pointermove", move);
      window.removeEventListener("pointerup", finish);
      window.removeEventListener("pointercancel", finish);
      dragging = false;
      render();
    };
    window.addEventListener("pointermove", move);
    window.addEventListener("pointerup", finish);
    window.addEventListener("pointercancel", finish);
  }

  viewport.addEventListener("pointerdown", (event) => {
    if (event.button === 1) {
      event.preventDefault(); // no browser autoscroll
      startPan(event);
      return;
    }
    const rect = viewport.getBoundingClientRect();
    const onScrollbar = event.clientX - rect.left - viewport.clientLeft >= viewport.clientWidth
      || event.clientY - rect.top - viewport.clientTop >= viewport.clientHeight;
    if (event.button !== 0 || onScrollbar) return;
    event.preventDefault();
    if (document.activeElement instanceof HTMLElement) document.activeElement.blur();
    startMarquee(event);
  });
  viewport.addEventListener("mousedown", (event) => { if (event.button === 1) event.preventDefault(); });
  viewport.addEventListener("wheel", (event) => {
    if (!event.ctrlKey) return;
    event.preventDefault(); // no browser zoom
    setZoom(scale * Math.exp(-clamp(event.deltaY, -100, 100) / 400), event);
  }, { passive: false });

  function startPan(event) {
    const { scrollLeft, scrollTop } = viewport;
    const move = (e) => {
      viewport.scrollLeft = scrollLeft - (e.clientX - event.clientX);
      viewport.scrollTop = scrollTop - (e.clientY - event.clientY);
    };
    const finish = () => {
      window.removeEventListener("pointermove", move);
      window.removeEventListener("pointerup", finish);
      window.removeEventListener("pointercancel", finish);
    };
    window.addEventListener("pointermove", move);
    window.addEventListener("pointerup", finish);
    window.addEventListener("pointercancel", finish);
  }

  // next: scale or null (fit). The page point under `pointer` (default: the window's centre) stays.
  function setZoom(next, pointer) {
    const frame = viewport.getBoundingClientRect();
    const x = pointer ? pointer.clientX : frame.left + viewport.clientWidth / 2;
    const y = pointer ? pointer.clientY : frame.top + viewport.clientHeight / 2;
    const before = stage.getBoundingClientRect();
    const px = (x - before.left) / scale;
    const py = (y - before.top) / scale;
    zoom = next === null ? null : clamp(next, MIN_ZOOM, MAX_ZOOM);
    resizeStage(true);
    const after = stage.getBoundingClientRect();
    viewport.scrollLeft += after.left + px * scale - x;
    viewport.scrollTop += after.top + py * scale - y;
  }

  function renderStage() {
    // The frame dims what hangs over the page edge.
    stage.replaceChildren(...items.map(renderItem), el("div", "lcd-layout-frame"), ...selected().map(renderSelection));
  }

  // Sizes the page and the margin around it, which has room for all overhanging elements: a
  // scroll area cannot scroll to anything left of or above its content. refit: choose the scale
  // again; otherwise the page keeps its scale and its place in the window.
  function resizeStage(refit = false) {
    areaText.textContent = `Page area ${area.w} × ${area.h} px`;
    const bounds = boundsOf([{ x: 0, y: 0, ...area }, ...items]);
    const over = {
      left: -bounds.x, top: -bounds.y,
      right: bounds.x + bounds.w - area.w, bottom: bounds.y + bounds.h - area.h,
    };
    const margin = (side) => Math.max(STAGE_MARGIN, over[side] * scale + STAGE_MARGIN / 2);
    if (refit) {
      // Largest scale at which the page and both margins fit, whichever part of margin() applies.
      const fit = (space, size, a, b) => Math.min(...[[0, 0], [1, 0], [0, 1], [1, 1]].map(([m, n]) =>
        (space - STAGE_MARGIN * (2 - (m + n) / 2)) / (size + m * a + n * b)));
      scale = zoom ?? clamp(Math.min(fit(viewport.offsetWidth - 4, area.w, over.left, over.right),
        fit(viewport.offsetHeight - 4, area.h, over.top, over.bottom)), 0.05, 1);
    }
    const before = stage.getBoundingClientRect();
    zoomText.textContent = `${Math.round(scale * 100)} %`;
    stage.style.setProperty("--zoom", scale);
    stage.style.width = `${area.w}px`;
    stage.style.height = `${area.h}px`;
    stage.style.transform = `scale(${scale})`;
    stage.style.backgroundSize = `${grid}px ${grid}px`;
    stage.classList.toggle("with-grid", showGrid.checked);
    stageBox.style.width = `${area.w * scale}px`;
    stageBox.style.height = `${area.h * scale}px`;
    stageBox.style.padding = ["top", "right", "bottom", "left"].map((side) => `${margin(side)}px`).join(" ");
    if (refit) return;
    const after = stage.getBoundingClientRect();
    viewport.scrollLeft += after.left - before.left;
    viewport.scrollTop += after.top - before.top;
  }

  // ---- Properties ----
  function property(label, input) {
    const row = el("label", "lcd-layout-property");
    row.append(el("span", "", label), input);
    properties.appendChild(row);
    return input;
  }

  function selectProperty(label, options, value, onChange) {
    const input = el("select");
    options.forEach(([optionValue, text]) => input.add(new Option(text, optionValue, false, String(optionValue) === String(value))));
    input.addEventListener("change", () => onChange(input.value));
    return property(label, input);
  }

  function numberProperty(label, value, min, max, onChange) {
    const input = el("input");
    input.type = "number";
    input.min = min;
    input.max = max;
    input.value = value;
    input.addEventListener("change", () => {
      const next = input.value === "" ? value : clamp(Math.round(Number(input.value)), min, max);
      input.value = next;
      onChange(next);
    });
    return property(label, input);
  }

  function checkProperty(label, checked, onChange) {
    const input = el("input");
    input.type = "checkbox";
    input.checked = checked;
    input.addEventListener("change", () => onChange(input.checked));
    return property(label, input);
  }

  function colorProperty(label, key, fallback, targets) {
    const row = el("div", "lcd-layout-color");
    const input = el("input");
    input.type = "color";
    input.value = targets[0][key] || fallback;
    input.addEventListener("input", () => {
      targets.forEach((item) => { item[key] = input.value; });
      renderStage();
    });
    const reset = button("Default", (event) => {
      event.preventDefault();
      targets.forEach((item) => { delete item[key]; });
      input.value = fallback;
      renderStage();
      commit();
    });
    row.append(input, reset);
    property(label, row);
  }

  const noteOptions = (from, to, step = 1) => Array.from({ length: Math.floor((to - from) / step) + 1 }, (_, n) => [from + n * step, `${noteLabel(from + n * step)} (${from + n * step})`]);

  // Keyboards and pads: what they play. Properties of the kind apply to all chosen ones of it.
  function renderNoteProperties(chosen) {
    const notes = chosen.filter(isNotes);
    const change = (targets, key, convert = Number) => (value) => {
      targets.forEach((item) => { item[key] = convert(value); });
      render();
    };
    const keyboards = notes.filter((item) => item.t === "keys");
    if (keyboards.length) {
      selectProperty("Lowest key", noteOptions(0, 108, 12), Math.floor((keyboards[0].first ?? 48) / 12) * 12, change(keyboards, "first"));
      selectProperty("Octaves", [1, 2, 3, 4, 5].map((n) => [n, n]), keyboards[0].oct ?? 2, change(keyboards, "oct"));
    }
    const pads = notes.filter((item) => item.t === "pads");
    if (pads.length) {
      const item = pads[0], scale = item.mode === "scale";
      numberProperty("Rows", item.rows ?? 4, 1, 8, change(pads, "rows"));
      numberProperty("Columns", item.cols ?? 4, 1, 8, change(pads, "cols"));
      selectProperty("Play", [["drums", "Drums"], ["scale", "Scale"]], item.mode || "drums", (value) => {
        pads.forEach((pad) => {
          if (pad.mode !== value) pad.first = value === "scale" ? 48 : 36;
          pad.mode = value;
        });
        render();
      });
      if (scale) {
        selectProperty("Lowest note", noteOptions(0, 115), item.first ?? 48, change(pads, "first"));
        selectProperty("Scale", QUANTIZER_SCALES.slice(0, QUANTIZER_CUSTOM).map(([name], n) => [n, name]), item.scale ?? 1, change(pads, "scale"));
      } else if (chosen.length === 1) {
        const all = padsOf(item);
        editedPad = Math.min(editedPad, all.length - 1);
        const edit = (values) => { // new arrays: the undo history and the stored layout keep theirs
          const next = padsOf(item);
          Object.assign(next[editedPad], values);
          item.notes = next.map((pad) => pad.note);
          item.names = next.map((pad) => pad.name);
        };
        const label = ({ note, name }, n) => `${n + 1}: ${name || noteLabel(note)}`;
        selectProperty("Pad", all.map((pad, n) => [n, label(pad, n)]), editedPad, (value) => {
          editedPad = Number(value);
          render();
        }).title = "1 is at the bottom left";
        const pad = all[editedPad];
        selectProperty("Pad note", noteOptions(0, 127), pad.note, (value) => {
          const note = Number(value), now = padsOf(item)[editedPad];
          edit({ note, name: now.name === drumName(now.note) ? drumName(note) : now.name }); // an own name stays
          render();
        });
        const input = el("input");
        input.type = "text";
        input.maxLength = MAX_PAD_NAME;
        input.placeholder = noteLabel(pad.note);
        input.value = pad.name;
        input.addEventListener("input", () => {
          input.value = input.value.replace(/[^\x20-\x7e]/g, "").slice(0, MAX_PAD_NAME); // the display font has nothing else
          edit({ name: input.value });
          renderStage();
        });
        property("Pad name", input);
      }
    }
    if (notes.length) {
      numberProperty("MIDI channel", notes[0].ch ?? 1, 1, 16, change(notes, "ch"));
      selectProperty("Velocity", [["position", "By position"], ["fixed", "Fixed (100)"]], notes[0].vel || "position", (value) => {
        notes.forEach((item) => {
          if (value === "fixed") item.vel = value;
          else delete item.vel;
        });
        render();
      });
    }
  }

  function renderProperties() {
    const chosen = selected();
    arrangeButtons.forEach(({ node, min }) => { node.disabled = chosen.length < min; });
    properties.replaceChildren(el("h4", "", chosen.length > 1 ? `${chosen.length} elements` : "Properties"));
    if (chosen.length === 0) {
      properties.appendChild(el("p", "lcd-layout-note",
        "Select an element. Shift-click or a frame drawn on the empty area selects several, Alt-click the element below, a double click on a box also what lies on it. Arrow keys move by 1 px (with Shift by one grid step), Del removes."));
      return;
    }
    const first = chosen[0];
    if (chosen.length === 1) {
      if (isControl(first)) properties.appendChild(el("p", "lcd-layout-note", controlByKey.get(controlKey(first)).name));
      ["x", "y", "w", "h"].forEach((key) => {
        const input = el("input");
        input.type = "number";
        input.value = first[key];
        input.addEventListener("change", () => {
          if (input.value !== "") first[key] = Number(input.value);
          fitItem(first, area);
          render();
        });
        property({ x: "X", y: "Y", w: "Width", h: "Height" }[key], input);
      });
      numberProperty("Layer", items.indexOf(first) + 1, 1, items.length, (layer) => {
        items = items.filter((item) => item !== first);
        items.splice(layer - 1, 0, first);
        render();
      }).title = "1 is at the back";
      if (first.t === "label" || first.t === "nav") {
        const input = el("input");
        const note = el("p", "lcd-layout-note");
        const check = () => {
          note.textContent = /[^\x20-\x7e°•]/.test(first.text) ? "The display font has no umlauts or special characters." : "";
        };
        input.type = "text";
        input.maxLength = MAX_TEXT_BYTES;
        input.value = first.text;
        input.addEventListener("input", () => {
          first.text = limitText(input.value);
          if (first.text !== input.value) input.value = first.text;
          check();
          renderStage();
        });
        property("Text", input);
        properties.appendChild(note);
        check();
      }
      if (first.t === "nav") {
        const missing = !pages.some((page) => page.id === first.target);
        const options = pages.map((page) => [page.id, page.title]);
        if (missing) options.unshift([first.target, "target missing"]);
        const input = selectProperty("Go to page", options, first.target, (value) => {
          first.target = value;
          render();
        });
        input.classList.toggle("target-missing", missing);
      }
    }
    renderNoteProperties(chosen);
    const fontOptions = fonts.map((size) => [size, `${size} px`]);
    // Sets item[key] on all targets; the default value is not stored.
    const setOption = (key, fallback, targets) => (value) => {
      targets.forEach((item) => {
        if (value === fallback) delete item[key];
        else item[key] = value;
      });
      renderStage();
    };
    const setFont = (key, targets) => (value) => {
      targets.forEach((item) => { item[key] = Number(value); });
      renderStage();
    };
    const controlsOnly = chosen.filter(isControl);
    const texts = chosen.filter((item) => item.t !== "box");
    if (texts.length) selectProperty(controlsOnly.length ? "Name size" : "Font size", fontOptions, texts[0].font, setFont("font", texts));
    if (controlsOnly.length) {
      selectProperty("Name", [["bottom", "Bottom"], ["top", "Top"], ["none", "Hidden"]], controlsOnly[0].name || "bottom",
        setOption("name", "bottom", controlsOnly));
    }
    const valued = controlsOnly.filter((item) => !["vu", "grid", "env"].includes(item.t));
    if (valued.length) {
      checkProperty("Show value", valued[0].showValue !== false, setOption("showValue", true, valued));
      selectProperty("Value size", fontOptions, valued[0].valueFont, setFont("valueFont", valued));
    }
    const sequencers = chosen.filter((item) => item.t === "grid" || item.t === "steps");
    const moving = chosen.filter((item) => ["grid", "steps", "env"].includes(item.t));
    if (moving.length) checkProperty("Playhead", moving[0].playhead !== false, setOption("playhead", true, moving));
    if (sequencers.some(tooSmall)) {
      properties.appendChild(el("p", "lcd-layout-note", `Cells or sliders smaller than ${MIN_TOUCH} px are hard to hit with a finger.`));
    }
    const knobs = chosen.filter((item) => item.t === "knob");
    if (knobs.length) {
      selectProperty("Type", [["bar", "Bar"], ["fader", "Fader"]], knobs[0].look || "bar", setOption("look", "bar", knobs));
    }
    const labels = chosen.filter((item) => item.t === "label");
    if (labels.length === chosen.length) {
      selectProperty("Alignment", [["left", "Left"], ["center", "Center"], ["right", "Right"]], first.align || "left", (value) => {
        labels.forEach((item) => { item.align = value; });
        renderStage();
      });
    }
    if (controlsOnly.length) {
      checkProperty("Background", controlsOnly[0].background !== false, setOption("background", true, controlsOnly));
    }
    const boxes = chosen.filter((item) => item.t === "box");
    if (boxes.length) {
      checkProperty("Fill", boxes[0].fill !== false, setOption("fill", true, boxes));
      colorProperty("Fill color", "color", THEME.card, boxes);
      numberProperty("Border", boxes[0].border ?? 1, 0, 8, setOption("border", 1, boxes));
      colorProperty("Border color", "borderColor", THEME.line, boxes);
      numberProperty("Radius", boxes[0].radius ?? 4, 0, 32, setOption("radius", 4, boxes));
    }
    const filled = texts.filter((item) => item.t !== "label" && item.t !== "vu");
    if (filled.length) colorProperty("Color", "color", isView(filled[0]) ? THEME.view : filled[0].t === "knob" || isNotes(filled[0]) ? THEME.accent : THEME.button, filled);
    const colored = texts.filter((item) => item.t !== "keys");
    if (colored.length) colorProperty("Text color", "textColor", THEME.text, colored);
    const removeButton = button("Remove", removeSelected, "Remove (Del)");
    removeButton.insertAdjacentHTML("afterbegin", ICONS.remove);
    properties.appendChild(removeButton);
  }

  function tooSmall(item) {
    const { steps, tracks } = controlByKey.get(controlKey(item));
    const name = item.name === "none" ? 0 : lineHeight(item.font);
    return (item.w - 4) / steps < MIN_TOUCH || (item.t === "grid" && (item.h - 4 - name) / tracks < MIN_TOUCH);
  }

  function removeSelected() {
    items = items.filter((item) => !selection.has(item));
    selection = new Set();
    render();
  }

  function render() {
    resizeStage();
    renderPalette();
    renderTree();
    renderStage();
    renderProperties();
    commit();
  }

  // Property inputs change the items themselves; a finished change is one undo step.
  modal.addEventListener("change", () => {
    commit();
    renderTree();
  });

  // Capture phase on window: the canvas behind has its own shortcuts (Del removes widgets).
  function onKeyDown(event) {
    event.stopPropagation();
    if (event.key === "Escape") {
      event.preventDefault();
      cancel();
      return;
    }
    if (event.target instanceof Element && event.target.closest('input:not([type="checkbox"]), select')) return;
    const key = event.key.toLowerCase();
    if ((event.ctrlKey || event.metaKey) && (key === "z" || key === "y")) {
      event.preventDefault();
      stepHistory(key === "z" && !event.shiftKey ? -1 : 1);
      return;
    }
    if (selection.size === 0) return;
    if ((event.ctrlKey || event.metaKey) && (event.key === "ArrowUp" || event.key === "ArrowDown")) {
      event.preventDefault();
      changeLayer(event.key === "ArrowUp", event.shiftKey);
      return;
    }
    const step = event.shiftKey ? grid : 1;
    const direction = { ArrowLeft: [-step, 0], ArrowRight: [step, 0], ArrowUp: [0, -step], ArrowDown: [0, step] }[event.key];
    if (direction) {
      const list = selected();
      moveItems(list, list.map((item) => ({ ...item })), ...direction);
      render();
    } else if (event.key === "Delete" || event.key === "Backspace") {
      removeSelected();
    } else {
      return;
    }
    event.preventDefault();
  }

  const resizeObserver = new ResizeObserver(() => resizeStage(zoom === null));
  function close() {
    window.removeEventListener("keydown", onKeyDown, true);
    resizeObserver.disconnect();
    overlay.remove();
    editorOpen = false;
  }

  editorOpen = true;
  window.addEventListener("keydown", onKeyDown, true);
  document.body.appendChild(overlay);
  resizeObserver.observe(viewport, { box: "border-box" }); // not when scroll bars come and go
  resizeStage(true);
  render();
}
