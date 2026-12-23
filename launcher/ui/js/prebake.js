// The AI texture bake as the Settings page shows it: toa.exe --prebake-textures prints one "prebake <kind> key=value ..."
// line per event (launcher/prebake.h), and the launcher sends its own status (running, paused, why it waits, how the last
// run ended). This module only reads them; settings.js draws the row.
import { bytes } from './ui.js';
import { gameName } from './app.js';

const KINDS = ['start', 'scope', 'progress', 'end'];
// The plain counts are the first tier (the textures of most scenes, kept for good); the "2" ones the second tier (battle
// and the rest, kept while the cache has room).
const NUMBERS = new Set(['scale', 'cap', 'unpinned', 'tier', 'total', 'texels', 'done', 'doneTexels', 'totalTexels', 'bytes',
  'total2', 'texels2', 'done2', 'doneTexels2', 'totalTexels2', 'bytes2', 'seconds', 'failed']);
const WORDS = new Set(['result', 'why', 'cvm']);

// {kind, ...fields} for a bake line, or null for anything else. Only known fields are taken; a number that does not
// read as one is left out.
export function parseLine(text) {
  if (typeof text !== 'string') return null;
  const words = text.trim().split(/\s+/);
  if (words[0] !== 'prebake' || !KINDS.includes(words[1])) return null;
  const line = { kind: words[1] };
  for (const word of words.slice(2)) {
    const eq = word.indexOf('=');
    if (eq <= 0) continue;
    const key = word.slice(0, eq);
    const value = word.slice(eq + 1);
    if (NUMBERS.has(key) && /^\d+(\.\d+)?$/.test(value)) line[key] = Number(value);
    else if (WORDS.has(key) && /^[A-Za-z0-9._-]{1,64}$/.test(value)) line[key] = value;
  }
  return line;
}

export function createModel() {
  return {
    loaded: false, run: 0, running: false, paused: false, hold: '', result: '', code: 0, error: '', bakedBytes: 0,
    background: false, backgroundState: '', ...RUN,
  };
}

const RUN = {
  cap: 0, scoped: false, done: 0, total: 0, texels: 0, totalTexels: 0, bytes: null,
  done2: 0, total2: 0, texels2: 0, totalTexels2: 0, bytes2: null, why: '',
};

function resetRun(model) {
  Object.assign(model, RUN);
}

// One line of the run `run` (the launcher's count); a line of another run is dropped. True when the model changed.
export function applyLine(model, text, run = model.run) {
  if (run !== model.run) return false;
  const line = parseLine(text);
  if (!line) return false;
  const has = (key) => typeof line[key] === 'number';
  switch (line.kind) {
    case 'start':
      resetRun(model);
      if (has('cap')) model.cap = line.cap;
      break;
    case 'scope':
      model.scoped = true;
      if (has('total')) model.total = line.total;
      if (has('texels')) model.totalTexels = line.texels;
      if (has('done')) model.done = line.done;
      if (has('doneTexels')) model.texels = line.doneTexels;
      if (has('bytes')) model.bytes = line.bytes;
      if (has('total2')) model.total2 = line.total2;
      if (has('texels2')) model.totalTexels2 = line.texels2;
      if (has('done2')) model.done2 = line.done2;
      if (has('doneTexels2')) model.texels2 = line.doneTexels2;
      if (has('bytes2')) model.bytes2 = line.bytes2;
      break;
    case 'progress':
      if ((line.done ?? 0) + (line.done2 ?? 0) < model.done + model.done2) return false; // an older line that arrived late
      model.scoped = true;
      if (has('done')) model.done = line.done;
      if (has('total')) model.total = line.total;
      if (has('texels')) model.texels = line.texels;
      if (has('totalTexels')) model.totalTexels = line.totalTexels;
      if (has('bytes')) model.bytes = line.bytes;
      if (has('done2')) model.done2 = line.done2;
      if (has('total2')) model.total2 = line.total2;
      if (has('texels2')) model.texels2 = line.texels2;
      if (has('totalTexels2')) model.totalTexels2 = line.totalTexels2;
      if (has('bytes2')) model.bytes2 = line.bytes2;
      break;
    default: // end
      model.why = line.why ?? '';
      if (has('done')) model.done = line.done;
      if (has('total')) model.total = line.total;
      if (has('bytes')) model.bytes = line.bytes;
      if (has('done2')) model.done2 = line.done2;
      if (has('total2')) model.total2 = line.total2;
      if (has('bytes2')) model.bytes2 = line.bytes2;
  }
  return true;
}

// The launcher's status ("prebake" event, init.prebake): replaces the model, the run's last lines included.
export function applyStatus(model, status) {
  if (!status || typeof status !== 'object') return;
  Object.assign(model, {
    loaded: true,
    run: Number(status.run) || 0,
    running: status.running === true,
    paused: status.paused === true,
    hold: typeof status.hold === 'string' ? status.hold : '',
    result: typeof status.result === 'string' ? status.result : '',
    code: Number(status.code) || 0,
    error: typeof status.error === 'string' ? status.error : '',
    bakedBytes: Number(status.bakedBytes) || 0,
    whilePlaying: status.whilePlaying !== false,
    background: status.background === true,
    backgroundState: typeof status.backgroundState === 'string' ? status.backgroundState : '',
  });
  resetRun(model);
  for (const text of Array.isArray(status.lines) ? status.lines : []) applyLine(model, text);
}

// Share of the first tier done, 0-100, by texels (a big texture takes longer than a small one); by count without texels.
export function percent(model) {
  const ratio = model.totalTexels > 0 ? model.texels / model.totalTexels : model.total > 0 ? model.done / model.total : 0;
  return Math.max(0, Math.min(100, Math.floor(ratio * 100)));
}

// The same for the second tier.
export function percent2(model) {
  const ratio = model.totalTexels2 > 0 ? model.texels2 / model.totalTexels2 : model.total2 > 0 ? model.done2 / model.total2 : 0;
  return Math.max(0, Math.min(100, Math.floor(ratio * 100)));
}

// The first tier is all there (the scenes most played look their best); the second may still be under way.
export function firstTierReady(model) {
  return model.scoped && model.total > 0 && model.done >= model.total;
}

const WHY = {
  'cache-off': 'the texture cache is off in toa.ini',
  'no-disc': 'the disc image is missing',
  disc: 'the disc image could not be read',
  'cache-folder': 'the texture folder could not be made or written to',
  'drive-full': 'the drive is full. Free some space, then start again.',
};

function count(value) {
  return Number(value).toLocaleString('en-US');
}

function hex(code) {
  return `0x${(code >>> 0).toString(16).toUpperCase().padStart(8, '0')}`;
}

// What the row shows: key (the state's name), text (what happens), detail (the size, or a note), bar (a percent, null
// for a bar without an end, undefined for none) and action ({label, action, style} or null).
export function describe(model) {
  const ready = firstTierReady(model);
  const pct = ready && model.total2 > 0 ? percent2(model) : percent(model);
  const size = model.running && model.bytes !== null ? model.bytes + (model.bytes2 ?? 0) : model.bakedBytes;
  const used = (size > 0 ? `${bytes(size)} used` : 'Nothing prepared yet') + (model.background ? ' \u00b7 runs without the launcher' : '');
  const pause = { label: 'Pause', action: 'pause', style: 'text' };
  const resume = { label: 'Resume', action: 'resume', style: 'tonal' };
  const lastBar = model.scoped ? pct : undefined;
  // The bake never runs beside the game; with "Prepare while playing" the game stores what it needs (the size moves).
  const playing = { key: 'waiting', text: model.whilePlaying ? 'Paused while you play. The game prepares the textures it needs.' : 'Paused while you play',
    detail: used, bar: lastBar, action: null };
  if (model.running) {
    if (model.background && model.backgroundState === 'paused-game')
      return playing;
    if (model.background && model.backgroundState === 'paused-user')
      return { key: 'paused', text: model.scoped ? `Paused at ${pct}% from the tray icon` : 'Paused from the tray icon', detail: used, bar: lastBar, action: resume };
    if (model.background && model.backgroundState === 'paused-battery')
      return { key: 'waiting', text: 'Continues when the PC is plugged in', detail: used, bar: lastBar, action: pause };
    if (!model.scoped) return { key: 'checking', text: model.background ? 'Preparing in the background\u2026' : 'Checking the disc\u2026', detail: used, bar: null, action: pause };
    if (ready && model.total2 > model.done2)
      return { key: 'preparing2', text: `Ready \u00b7 adding ${count(model.done2)} of ${count(model.total2)} more \u00b7 ${pct}%`, detail: used, bar: pct, action: pause };
    if (ready)
      return { key: 'preparing2', text: 'Ready \u00b7 finishing\u2026', detail: used, bar: null, action: pause };
    return { key: 'preparing', text: `Preparing ${count(model.done)} of ${count(model.total)} \u00b7 ${pct}%`, detail: used, bar: pct, action: pause };
  }
  if (model.paused) {
    return { key: 'paused', text: (ready ? 'Ready \u00b7 ' : '') + (model.scoped ? `Paused at ${pct}%` : 'Paused'), detail: used, bar: lastBar, action: resume };
  }
  switch (model.result) {
    case 'done':
      return { key: 'ready', text: 'Ready', detail: used, bar: undefined, action: null };
    case 'cap': {
      // What it holds now: the preparation stops under the chosen size and leaves the rest for what the game meets.
      const used = (model.bytes ?? 0) + (model.bytes2 ?? 0) || model.bakedBytes;
      return { key: 'full', text: `Cache full at ${bytes(used)}`, detail: 'What fits is ready.', bar: undefined, action: null };
    }
    case 'stopped':
      return { key: 'paused', text: (ready ? 'Ready \u00b7 ' : '') + 'Stopped from the tray icon', detail: used, bar: lastBar, action: resume };
    case 'nonetwork':
      return { key: 'nogpu', text: 'Not available on this graphics card', detail: 'The upscaler does not run on this graphics card.', bar: undefined, action: null };
    case 'error':
    case 'crash': {
      const reason = model.error || WHY[model.why] || (model.result === 'crash'
        ? `${gameName()} ended with code ${hex(model.code)}` : `${gameName()} reported an error (logs\\prebake.log)`);
      return { key: 'stopped', text: `Stopped: ${reason}`, detail: used, bar: undefined, action: { label: 'Retry', action: 'resume', style: 'tonal' } };
    }
    default:
  }
  switch (model.hold) {
    case 'game':
      return playing;
    case 'background':
      return { key: 'checking', text: 'Preparing in the background\u2026', detail: used, bar: null, action: pause };
    case 'setup':
      return { key: 'setup', text: 'Starts once the game\'s files are set up', detail: used, bar: undefined, action: pause };
    case 'update':
      return { key: 'update', text: 'Continues after the update', detail: used, bar: lastBar, action: null };
    case '':
    case 'off':
      return { key: 'starting', text: 'Starting\u2026', detail: used, bar: undefined, action: null };
    default:
      return { key: 'idle', text: 'Not running', detail: used, bar: undefined, action: null };
  }
}
