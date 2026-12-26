// DSP of the Quantizer, Random, Chaos and Slew nodes, shared by the browser engine and the node
// faces in the editor. Mirrors main/audio/engine/nodes/{Quantizer,Random,Chaos,Slew}Node.h
// (tools/audio_engine_parity/modulator-cores.test.mjs compares both).
//
// Every core: params (same names and units as in a preset), set(name, value) and
// render(inputs, outputs, frames, sampleRate) - inputs[port] is null for a port without a cable.

const clamp = (value, lo, hi) => (!(value > lo) ? lo : value > hi ? hi : value);
const unitCv = (volts) => clamp(volts / 10, 0, 1);
const logCv = (volts, lo, hi) => lo * (hi / lo) ** unitCv(volts);
const blockValue = (inputs, port, fallback) => (inputs[port] ? inputs[port][0] : fallback);

// ---- Quantizer ----

export const QUANTIZER_SCALES = [
  ["Chromatic", 0xFFF], ["Major", 0xAB5], ["Minor", 0x5AD], ["Harmonic Minor", 0x9AD], ["Melodic Minor", 0xAAD],
  ["Major Pentatonic", 0x295], ["Minor Pentatonic", 0x4A9], ["Blues", 0x4E9], ["Dorian", 0x6AD], ["Phrygian", 0x5AB],
  ["Lydian", 0xAD5], ["Mixolydian", 0x6B5], ["Whole Tone", 0x555], ["Custom", null],
];
export const QUANTIZER_CUSTOM = QUANTIZER_SCALES.length - 1;
export const QUANTIZER_PORTS = ["in", "trigger", "root", "scale", "transpose"];
export const QUANTIZER_DEFAULTS = { rootNote: 0, scaleType: 1, customMask: 0xAB5, semitones: 0, range: 10 };

export function quantizerParam(name, value) {
  const v = Number(value);
  switch (name) {
    case "rootNote": return Math.round(clamp(v, 0, 11));
    case "scaleType": return Math.round(clamp(v, 0, QUANTIZER_CUSTOM));
    case "customMask": return Math.round(clamp(v, 0, 0xFFF));
    case "semitones": return Math.round(clamp(v, -24, 24));
    default: return clamp(v, 0, 10);
  }
}

const cvBand = (volts, count) => Math.min(count - 1, Math.floor((clamp(volts, 0, 10) * count) / 10));

export class QuantizerCore {
  constructor(params = {}) {
    this.params = { ...QUANTIZER_DEFAULTS };
    Object.entries(params).forEach(([name, value]) => this.set(name, value));
    this.note = -1;
    this.sounding = -1; // note including the transposition, for the keyboard on the node
    this.pulseLeft = 0;
    this.triggerWasHigh = false;
  }

  set(name, value) {
    if (name in QUANTIZER_DEFAULTS) this.params[name] = quantizerParam(name, value);
  }

  render(inputs, outputs, frames, sampleRate) {
    const p = this.params;
    const root = inputs[2] ? cvBand(inputs[2][0], 12) : p.rootNote;
    const scale = inputs[3] ? cvBand(inputs[3][0], QUANTIZER_SCALES.length) : p.scaleType;
    const transpose = inputs[4] ? Math.round((clamp(inputs[4][0], 0, 10) - 5) * 4.8) : p.semitones;
    const mask = (scale === QUANTIZER_CUSTOM ? p.customMask : QUANTIZER_SCALES[scale][1]) & 0xFFF || 0xFFF;
    const allowed = (note) => (mask >> ((note - root + 120) % 12)) & 1;
    const nearest = (pitch) => {
      let lower = Math.floor(pitch), upper = lower + 1;
      while (!allowed(lower)) lower -= 1;
      while (!allowed(upper)) upper += 1;
      return pitch - lower <= upper - pitch ? lower : upper;
    };
    const update = (volts, keep) => {
      const pitch = 60 + (clamp(volts, 0, 10) - 5) * 1.2 * p.range;
      const distance = Math.abs(pitch - this.note);
      if (keep && distance <= 0.5) return;
      const note = nearest(pitch);
      if (note === this.note || (keep && distance - Math.abs(pitch - note) < 0.1)) return;
      if (this.note >= 0) this.pulseLeft = Math.floor(0.01 * sampleRate);
      this.note = note;
    };
    const currentAllowed = this.note >= 0 && allowed(this.note);
    const [input, trigger] = inputs;
    for (let i = 0; i < frames; i += 1) {
      if (trigger) {
        const high = trigger[i] >= 5;
        if ((high && !this.triggerWasHigh) || this.note < 0) update(input ? input[i] : 0, false);
        this.triggerWasHigh = high;
      } else {
        update(input ? input[i] : 0, i > 0 || currentAllowed);
      }
      outputs[0][i] = clamp(5 + (this.note + transpose - 60) / 12, 0, 10);
      outputs[1][i] = this.pulseLeft > 0 ? 10 : 0;
      if (this.pulseLeft > 0) this.pulseLeft -= 1;
    }
    this.sounding = this.note + transpose;
  }
}

// ---- Random ----

export const RANDOM_PORTS = ["trigger", "reset", "rate", "smooth", "change", "probability"];
export const RANDOM_DEFAULTS = {
  rate: 6, smooth: 0, change: 0, probability: 10, min: 0, max: 10, gateLength: 50, length: 0, seed: 1,
};
export const RANDOM_MAX_LENGTH = 16;
export const RANDOM_MAX_SEED = 999999;
export const randomRateHz = (volts) => logCv(volts, 0.01, 50);

export function randomParam(name, value) {
  const v = Number(value);
  switch (name) {
    case "gateLength": return clamp(v, 1, 100);
    case "length": { const n = Math.round(clamp(v, 0, RANDOM_MAX_LENGTH)); return n < 2 ? 0 : n; }
    case "seed": return Math.floor(clamp(v, 0, RANDOM_MAX_SEED));
    default: return clamp(v, 0, 10);
  }
}

function mix(x) {
  x ^= x >>> 16;
  x = Math.imul(x, 0x7feb352d);
  x ^= x >>> 15;
  x = Math.imul(x, 0x846ca68b);
  return (x ^ (x >>> 16)) >>> 0;
}
const unit = (x) => (x >>> 8) / 16777216;

// The loop a seed stands for: 16 steps of { value, gate }, each 0..1.
export function randomLoop(seed, voice = 0) {
  const base = (mix((seed + 1) >>> 0) + Math.imul(voice, 0x9E3779B9)) >>> 0;
  return Array.from({ length: RANDOM_MAX_LENGTH }, (_, i) =>
    ({ value: unit(mix((base + 2 * i + 1) >>> 0)), gate: unit(mix((base + 2 * i + 2) >>> 0)) }));
}

export class RandomCore {
  constructor(params = {}, voice = 0, entropy = Math.floor(Math.random() * 0x100000000)) {
    this.params = { ...RANDOM_DEFAULTS };
    this.voice = voice;
    this.rng = entropy >>> 0;
    this.loop = randomLoop(this.params.seed, voice);
    Object.entries(params).forEach(([name, value]) => this.set(name, value));
    this.from = this.target = this.loop[0].value;
    this.output = this.params.min;
    this.phase = 0;
    this.position = -1;
    this.triggerIncrement = 0;
    this.sinceTrigger = 0;
    this.started = this.gateOn = this.triggerWasHigh = this.resetWasHigh = false;
  }

  set(name, value) {
    if (!(name in RANDOM_DEFAULTS)) return;
    this.params[name] = randomParam(name, value);
    if (name === "seed") this.loop = randomLoop(this.params.seed, this.voice);
  }

  _next() {
    this.rng = (this.rng + 0x9E3779B9) >>> 0;
    return unit(mix(this.rng));
  }

  _valueAt(phase, smooth) {
    if (smooth <= 0 || phase >= smooth) return this.target;
    const g = phase / smooth;
    return this.from + (this.target - this.from) * g * g * (3 - 2 * g);
  }

  _step(smooth, change, probability) {
    this.from = this._valueAt(this.phase, smooth);
    let gate;
    const { length } = this.params;
    if (length > 0) {
      this.position = this.position + 1 < length ? this.position + 1 : 0;
      if (change > 0 && this._next() < change) this.loop[this.position] = { value: this._next(), gate: this._next() };
      this.target = this.loop[this.position].value;
      gate = this.loop[this.position].gate;
    } else {
      this.target = this._next();
      gate = this._next();
    }
    this.gateOn = gate < probability;
  }

  render(inputs, outputs, frames, sampleRate) {
    const p = this.params;
    const [trigger, reset] = inputs;
    const rate = randomRateHz(blockValue(inputs, 2, p.rate));
    const smooth = unitCv(blockValue(inputs, 3, p.smooth));
    const change = unitCv(blockValue(inputs, 4, p.change));
    const probability = unitCv(blockValue(inputs, 5, p.probability));
    const gateLength = p.gateLength / 100;
    let inc = trigger ? this.triggerIncrement || 2 / sampleRate : rate / sampleRate;
    for (let i = 0; i < frames; i += 1) {
      if (reset) {
        const high = reset[i] >= 5;
        if (high && !this.resetWasHigh) { this.position = -1; this.started = false; }
        this.resetWasHigh = high;
      }
      if (trigger) {
        const high = trigger[i] >= 5;
        if (high && !this.triggerWasHigh) {
          if (this.sinceTrigger > 0) inc = this.triggerIncrement = 1 / this.sinceTrigger;
          this.sinceTrigger = 0;
          this._step(smooth, change, probability);
          this.phase = 0;
        }
        this.triggerWasHigh = high;
        this.sinceTrigger += 1;
      } else if (!this.started || this.phase >= 1) {
        this._step(smooth, change, probability);
        this.phase = this.started ? this.phase - 1 : 0;
        this.started = true;
      }
      outputs[0][i] = p.min + this._valueAt(this.phase, smooth) * (p.max - p.min);
      this.output = outputs[0][i]; // for the picture on the node
      outputs[1][i] = this.gateOn && this.phase < gateLength ? 10 : 0;
      this.phase += inc;
      if (trigger && this.phase > 1) this.phase = 1;
    }
  }
}

// ---- Chaos ----

export const CHAOS_PORTS = ["reset", "rate", "chaos", "gain"];
export const CHAOS_DEFAULTS = { model: 0, rate: 5, chaos: 2, gain: 10 };
export const CHAOS_MODELS = ["Lorenz", "Rössler"];
export const chaosRateHz = (volts) => logCv(volts, 0.01, 20);
const CHAOS_STEP_FRAMES = 128; // the firmware integrates once per audio block

export const chaosParam = (name, value) =>
  (name === "model" ? (Number(value) >= 0.5 ? 1 : 0) : clamp(Number(value), 0, 10));

export class ChaosCore {
  constructor(params = {}, voice = 0) {
    this.params = { ...CHAOS_DEFAULTS };
    this.voice = voice;
    this.last = [5, 5, 5];
    this.resetWasHigh = false;
    Object.entries(params).forEach(([name, value]) => this.set(name, value));
    this.restart();
  }

  set(name, value) {
    if (!(name in CHAOS_DEFAULTS)) return;
    const next = chaosParam(name, value);
    const restart = name === "model" && next !== this.params.model;
    this.params[name] = next;
    if (restart) this.restart();
  }

  restart() {
    this.p = [1 + 0.37 * this.voice, 1, this.params.model ? 0.1 : 20];
  }

  _derive([x, y, z], shape) {
    return this.params.model
      ? [-y - z, x + 0.2 * y, 0.2 + z * (x - shape)]
      : [10 * (y - x), x * (shape - z) - y, x * y - (8 / 3) * z];
  }

  _shape(amount) {
    if (this.params.model) {
      const c = 6.5 * amount;
      return {
        shape: 2.5 + c, period: 5.8,
        centre: [0.5 + 0.18 * c, -0.65 - 0.25 * c, 1.6 + 3.8 * c], half: [4.2 + 1.8 * c, 3.8 + 1.7 * c, 1.6 + 3.8 * c],
      };
    }
    const r = 35 * amount - 3;
    return {
      shape: 28 + r, period: 0.75 * Math.sqrt(28 / (28 + r)),
      centre: [0, 0, 0.93 * (27 + r)], half: [19.5 + 0.37 * r, 27 + 0.8 * r, 23.5 + 0.72 * r],
    };
  }

  // Advances by `cycles` orbits; returns the three axes as -1..1.
  advance(cycles, amount) {
    const { shape, period, centre, half } = this._shape(amount);
    const total = cycles * period;
    const steps = 1 + Math.floor(total / (this.params.model ? 0.1 : 0.02));
    const dt = total / steps;
    const at = (d, h) => this.p.map((v, k) => v + d[k] * h);
    for (let n = 0; n < steps; n += 1) {
      const a = this._derive(this.p, shape);
      const b = this._derive(at(a, dt / 2), shape);
      const c = this._derive(at(b, dt / 2), shape);
      const d = this._derive(at(c, dt), shape);
      this.p = this.p.map((v, k) => v + (dt / 6) * (a[k] + 2 * b[k] + 2 * c[k] + d[k]));
    }
    if (!(this.p.reduce((sum, v) => sum + Math.abs(v), 0) < 1000)) this.restart();
    return this.p.map((v, k) => clamp((v - centre[k]) / half[k], -1, 1));
  }

  render(inputs, outputs, frames, sampleRate) {
    const p = this.params;
    for (let start = 0; start < frames; start += CHAOS_STEP_FRAMES) {
      const count = Math.min(CHAOS_STEP_FRAMES, frames - start);
      const cv = (port, fallback) => (inputs[port] ? inputs[port][start] : fallback);
      if (inputs[0]) {
        for (let i = start; i < start + count; i += 1) {
          const high = inputs[0][i] >= 5;
          if (high && !this.resetWasHigh) this.restart();
          this.resetWasHigh = high;
        }
      }
      const axes = this.advance((chaosRateHz(cv(1, p.rate)) * count) / sampleRate, unitCv(cv(2, p.chaos)));
      this.axes = axes; // for the picture on the node
      const gain = 5 * unitCv(cv(3, p.gain));
      axes.forEach((value, axis) => {
        const from = this.last[axis];
        const end = 5 + value * gain;
        for (let i = 0; i < count; i += 1) outputs[axis][start + i] = from + ((end - from) * (i + 1)) / count;
        this.last[axis] = end;
      });
    }
  }
}

// ---- Slew ----

export const SLEW_PORTS = ["in", "rise", "fall"];
export const SLEW_DEFAULTS = { rise: 2, fall: 2, exponential: 0, link: 1 };
export const slewSeconds = (volts) => 10 * unitCv(volts) ** 3;

export const slewParam = (name, value) =>
  (name === "exponential" || name === "link" ? (Number(value) >= 0.5 ? 1 : 0) : clamp(Number(value), 0, 10));

export class SlewCore {
  constructor(params = {}) {
    this.params = { ...SLEW_DEFAULTS };
    Object.entries(params).forEach(([name, value]) => this.set(name, value));
    this.primed = false;
    this.current = 0;
  }

  set(name, value) {
    if (name in SLEW_DEFAULTS) this.params[name] = slewParam(name, value);
  }

  render(inputs, outputs, frames, sampleRate) {
    const p = this.params;
    const speed = (volts) => {
      const samples = slewSeconds(volts) * sampleRate;
      if (samples < 1) return p.exponential ? 1 : 10;
      return p.exponential ? 1 - Math.exp(-4.6 / samples) : 10 / samples;
    };
    const rise = blockValue(inputs, 1, p.rise);
    const up = speed(rise);
    const down = p.link ? up : speed(blockValue(inputs, 2, p.fall));
    const [input] = inputs;
    if (!this.primed) { this.primed = true; this.current = input ? input[0] : 0; }
    for (let i = 0; i < frames; i += 1) {
      const distance = (input ? input[i] : 0) - this.current;
      if (p.exponential) this.current += distance * (distance > 0 ? up : down);
      else this.current += clamp(distance, -down, up);
      outputs[0][i] = this.current;
    }
  }
}

// type -> { ports, outputs, params, create } for the browser engine and the editor.
export const MODULATOR_NODES = {
  quantizer: { ports: QUANTIZER_PORTS, outputs: ["out", "trigger"], defaults: QUANTIZER_DEFAULTS, param: quantizerParam, create: (p) => new QuantizerCore(p) },
  random: { ports: RANDOM_PORTS, outputs: ["out", "gate"], defaults: RANDOM_DEFAULTS, param: randomParam, create: (p, voice) => new RandomCore(p, voice) },
  chaos: { ports: CHAOS_PORTS, outputs: ["x", "y", "z"], defaults: CHAOS_DEFAULTS, param: chaosParam, create: (p, voice) => new ChaosCore(p, voice) },
  slew: { ports: SLEW_PORTS, outputs: ["out"], defaults: SLEW_DEFAULTS, param: slewParam, create: (p) => new SlewCore(p) },
};
