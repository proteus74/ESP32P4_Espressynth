// Settings > MIDI & Clock: which preset a Program Change message selects. The device keeps the table
// (main/features/synth/program_table.hpp); every change here goes to it at once.

const $ = (id) => document.getElementById(id);

// deps: { showToast(text), fetchPresetList() }
export function createProgramNumbers(deps) {
  const table = $("programTable");
  let programs = {}; // "5" -> preset name
  let inputs = new Map(); // preset name -> its field

  const numberOf = (name) => Object.keys(programs).find((number) => programs[number] === name) || "";

  function fill(input, name) {
    input.value = input.dataset.saved = numberOf(name);
  }

  function show(names) {
    if (names.join("\n") === [...inputs.keys()].join("\n")) { // same rows: whoever is typing keeps the focus
      inputs.forEach((input, name) => { if (input !== document.activeElement || input.value === input.dataset.saved) fill(input, name); });
      return;
    }
    inputs = new Map();
    table.replaceChildren(...names.map((name) => {
      const row = document.createElement("label");
      row.className = "program-row";
      const input = document.createElement("input");
      Object.assign(input, { type: "number", min: "1", max: "128", step: "1", placeholder: "–" });
      fill(input, name);
      inputs.set(name, input);
      input.setAttribute("aria-label", `Program number of ${name}`);
      input.addEventListener("change", () => assign(name, input));
      const text = document.createElement("span");
      text.textContent = name;
      row.append(input, text);
      return row;
    }));
    $("programNumberAll").disabled = names.length === 0;
  }

  async function request(options) {
    const res = await fetch("/api/programs", options);
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    programs = (await res.json()).programs || {};
  }

  async function load() {
    try {
      await request();
    } catch {
      $("programNumbers").hidden = true; // older firmware
      return;
    }
    $("programNumbers").hidden = false;
    show(await deps.fetchPresetList());
  }

  async function change(body, input) {
    if (input) input.dataset.saved = input.value; // not being typed any more
    try {
      await request({ method: "POST", body: JSON.stringify(body) });
    } catch (err) {
      deps.showToast(`The program number was not saved: ${err.message}`);
    }
    load(); // the table shows what the device has
  }

  function assign(name, input) {
    const number = input.value === "" ? 0 : Number(input.value);
    if (input.validity.badInput || !Number.isInteger(number) || (input.value !== "" && (number < 1 || number > 128))) {
      deps.showToast("Program numbers go from 1 to 128");
      input.value = numberOf(name);
      return;
    }
    const taken = programs[number];
    if (taken && taken !== name && !confirm(`Program number ${number} belongs to “${taken}”. Give it to “${name}”?`)) {
      input.value = numberOf(name);
      return;
    }
    change({ name, number }, input);
  }

  $("programNumberAll").addEventListener("click", () => {
    if (Object.keys(programs).length > 0 && !confirm("Number all presets in the order of the list? This replaces the present numbers.")) return;
    change({ numberAll: true });
  });

  return { load };
}
