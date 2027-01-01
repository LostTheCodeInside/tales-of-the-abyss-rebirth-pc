// The Controls page: player 1's bindings (toa.ini [Pad1]) for the keyboard and the first gamepad. A binding changes
// by pressing the key or the gamepad control; the pad map lights up what is held, to check the bindings live.
import { state, readIni, setSetting } from './app.js';
import { call } from './bridge.js';
import { h, icon, clear, snackbar, dialog, paragraphs } from './ui.js';
import { row as settingRow, toggle, sliderRow, overrideNote } from './settings.js';
import {
  ACTIONS, RESERVED, fastPadName, keyFromCode, mouseFromEvent, keyLabel, padElements, firstPad, padFamily, padLabel, parseBinding, formatBinding, bindingOwner,
} from './input.js';

// These go through saveSettings, never savePad: a partial [Pad1] would unbind the other controls.
const FF = { key: 'FastForward', label: 'Fast-forward' };
const FF_MODE = 'Input.FastForwardMode';
const FF_KEY = 'Input.FastForwardKey';
const FF_PAD = 'Input.FastForwardPad';
const FF_DEFAULTS = { [FF_MODE]: 'hold', [FF_KEY]: 'Backspace', [FF_PAD]: '' };
const ROWS = [FF, ...ACTIONS];

let bindings = null; // action key -> parseBinding()
let version = 0; // goes up with every change of the bindings, here or in the game
let capturing = ''; // 'pad' or 'keyboard' while the box waits for a new binding
export const waitingFor = () => capturing;
let frame = 0;
let section = null;
const keysDown = new Set();
let lastPadId = '';

function load() {
  bindings = Object.fromEntries(ACTIONS.map(({ key }) => [key, parseBinding(state.pad[key])]));
}

export const controlsVersion = () => version;

// The bindings as toa.ini has them (the game's F1 panel changes them too), read when the version was `seen`. True when
// they were different. The page and an open dialog go on with these.
export function reloadControls(pad, seen) {
  if (version !== seen || ACTIONS.every(({ key }) => pad[key] === state.pad[key])) return false;
  state.pad = { ...pad };
  load();
  version += 1;
  return true;
}

function clone(value) {
  return JSON.parse(JSON.stringify(value));
}

async function save(previous, message, fastForward = null) {
  const pad = Object.fromEntries(ACTIONS.map(({ key }) => [key, formatBinding(bindings[key])]));
  const mine = ++version;
  try {
    await call('savePad', { pad });
    state.pad = pad;
    const restore = fastForward && version === mine ? setFastForward(fastForward) : null;
    if (message) {
      snackbar(message, previous ? {
        label: 'Undo',
        run: () => {
          if (version !== mine) return; // changed since: these are not the last ones any more
          bindings = previous;
          save(null, 'Undone', restore);
          render();
        },
      } : null);
    }
  } catch (error) {
    snackbar(error.message);
    load();
  }
  render();
}

function actionOf(key) {
  return ROWS.find((action) => action.key === key);
}

function setFastForward(values) {
  const previous = {};
  for (const [key, value] of Object.entries(values)) {
    previous[key] = state.settings[key] ?? FF_DEFAULTS[key];
    setSetting(key, value);
  }
  return previous;
}

function changeFastForward(values) {
  const previous = setFastForward(values);
  const mine = ++version;
  snackbar('Fast-forward updated', { label: 'Undo', run: () => {
    if (version !== mine) return;
    setFastForward(previous);
    render();
  } });
  render();
}

function sameElement(a, b) {
  return a.toLowerCase() === b.toLowerCase();
}

// Puts a key or a gamepad control on an action; another action that had it loses it (one control, one action).
function assign(actionKey, device, value) {
  if (actionKey === FF.key)
    return changeFastForward(device === 'pad' ? { [FF_PAD]: `SDL-0/${value}` } : { [FF_KEY]: value });
  const previous = clone(bindings);
  const list = device === 'pad' ? 'pad' : 'keys';
  const moved = [];
  for (const { key } of ACTIONS) {
    if (key === actionKey) continue;
    const before = bindings[key][list].length;
    bindings[key][list] = bindings[key][list].filter((item) => !sameElement(item, value));
    if (bindings[key][list].length !== before) moved.push(actionOf(key).label);
  }
  bindings[actionKey][list] = [value];
  const label = device === 'pad' ? padLabel(value, padFamily(firstPad())) : keyLabel(value);
  const action = actionOf(actionKey).label;
  save(previous, moved.length ? `${label} moved from ${moved.join(', ')} to ${action}` : `${action}: ${label}`);
}

function clearBinding(actionKey, device) {
  if (actionKey === FF.key)
    return changeFastForward(device === 'pad' ? { [FF_PAD]: '' } : { [FF_KEY]: 'None' });
  const previous = clone(bindings);
  bindings[actionKey][device === 'pad' ? 'pad' : 'keys'] = [];
  save(previous, `${actionOf(actionKey).label}: ${device === 'pad' ? 'gamepad' : 'keyboard'} cleared`);
}

function resetAction(actionKey) {
  if (actionKey === FF.key) return changeFastForward(FF_DEFAULTS);
  const previous = clone(bindings);
  const fallback = parseBinding(state.init.padDefaults[actionKey]);
  for (const { key } of ACTIONS) {
    if (key === actionKey) continue;
    bindings[key].keys = bindings[key].keys.filter((item) => !fallback.keys.some((other) => sameElement(item, other)));
    bindings[key].pad = bindings[key].pad.filter((item) => !fallback.pad.some((other) => sameElement(item, other)));
  }
  bindings[actionKey] = fallback;
  save(previous, `${actionOf(actionKey).label}: back to the default`);
}

async function resetAll() {
  const choice = await dialog({
    title: 'Reset every control?',
    iconName: 'reset',
    body: paragraphs('All buttons and stick directions go back to the defaults: face buttons on the arrow keys, the left stick on WASD, and the gamepad as on a PS2 pad. Fast-forward goes back to holding Backspace.'),
    actions: [
      { label: 'Cancel', value: false, autofocus: true },
      { label: 'Reset', value: true, kind: 'filled' },
    ],
  });
  if (!choice) return;
  const previous = clone(bindings);
  bindings = Object.fromEntries(ACTIONS.map(({ key }) => [key, parseBinding(state.init.padDefaults[key])]));
  save(previous, 'Controls reset to the defaults', FF_DEFAULTS);
}

// ---- Capture -----------------------------------------------------------------------------------------------

// Wait for the buttons that opened the dialog to come up. Keep a pair through a staggered release.
function fastPadCapture(pad, taken, error) {
  let previous = pad;
  let held = padElements(pad, true);
  let ready = !held.size;
  const pressed = new Set();
  return (current) => {
    const before = held;
    held = padElements(current, true);
    if (!current || current.id !== previous?.id || current.index !== previous?.index) {
      pressed.clear(); // a disconnect isn't a release
      ready = true;
    }
    previous = current;
    if (!ready) {
      ready = !held.size;
      return;
    }
    // A new button after the last one came up is a separate press, even on adjacent frames.
    if (pressed.size && ![...held].some((item) => before.has(item))) {
      const [a, b] = pressed;
      pressed.clear();
      ready = !held.size;
      if (!b) return taken(`SDL-0/${a}`) ? null : a;
      if ((a === 'Back' && b === 'Start') || (a === 'Start' && b === 'Back')) {
        error.textContent = 'Select + Start opens the settings panel. Try again.';
        return;
      }
      return `${a}+${b}`;
    }
    if (!pressed.size && held.size) error.textContent = '';
    for (const name of held) pressed.add(name);
    if (pressed.size > 2) {
      error.textContent = 'Release all buttons and try one or two.';
      pressed.clear();
      ready = false;
    }
  };
}

async function capture(actionKey, device) {
  if (capturing) return;
  capturing = device;
  if (state.running && await readIni(1000)) render(); // the game's F1 panel may have changed a button
  const action = actionOf(actionKey);
  const pad = firstPad();
  const fast = actionKey === FF.key;
  const error = h('div', { class: 'capture__error', role: 'alert' });
  const taken = (element) => {
    const owner = fast && bindingOwner(state.pad, element);
    if (owner) error.textContent = `Already bound to ${owner.label}. Clear it first or choose another.`;
    return owner;
  };
  const hint = device === 'pad'
    ? (pad ? `Listening to ${shortName(pad.id)}.` : 'No gamepad seen yet: connect it and press any button on it.')
    : 'Esc, F1 to F6, F8, F9 and F11 belong to the game window.';
  const mouse = device === 'keyboard' && !fast; // fast-forward takes a key
  const body = h('div', { class: `capture ${mouse ? 'capture--mouse' : ''}` },
    h('div', { class: 'capture__icon' }, icon(device === 'pad' ? 'gamepad' : 'keyboard', 'icon--lg')),
    h('div', {}, device === 'pad' ? (fast ? 'Press and release one button or two together' : 'Press a button or push a stick') : mouse ? 'Press a key, or click here with a mouse button' : 'Press a key'),
    h('div', { class: 'capture__hint' }, hint),
    error);
  let cleanup = () => {};
  const result = await dialog({
    title: `${action.label} · ${device === 'pad' ? 'gamepad' : 'keyboard'}`,
    body,
    actions: [
      { label: 'Clear', value: { clear: true } },
      { label: 'Cancel', value: null },
    ],
    dismissValue: null,
    onOpen: (element, finish) => {
      if (device === 'keyboard') {
        const onKey = (event) => {
          if (event.code === 'Escape') return; // the dialog's own cancel
          event.preventDefault();
          event.stopPropagation();
          const key = keyFromCode(event.code);
          if (!key) {
            error.textContent = 'The game has no name for that key; choose another.';
            return;
          }
          if (RESERVED[key]) {
            error.textContent = `${RESERVED[key]}; choose another key.`;
            return;
          }
          if (!taken(`Keyboard/${key}`)) finish({ value: key });
        };
        element.addEventListener('keydown', onKey, true);
        // Only a click in the box counts, and not the second one of a double click that opened it: Clear and Cancel stay clicks.
        const onMouse = (event) => {
          event.preventDefault();
          const button = event.detail > 1 ? null : mouseFromEvent(event);
          if (button) finish({ value: button });
        };
        const noMenu = (event) => event.preventDefault();
        if (mouse) {
          body.addEventListener('mousedown', onMouse);
          window.addEventListener('contextmenu', noMenu);
        }
        cleanup = () => {
          element.removeEventListener('keydown', onKey, true);
          setTimeout(() => window.removeEventListener('contextmenu', noMenu), 500); // the menu comes as the button goes up
        };
      } else {
        const currentPad = firstPad();
        let baseline = fast ? null : padElements(currentPad);
        const capturePair = fast && fastPadCapture(currentPad, taken, error);
        let running = true;
        const poll = () => {
          if (!running) return;
          const current = firstPad();
          let value;
          if (fast) value = capturePair(current);
          else {
            const held = padElements(current);
            value = [...held].find((item) => !baseline.has(item));
            baseline = held;
          }
          if (value) {
            finish({ value });
            return;
          }
          requestAnimationFrame(poll);
        };
        requestAnimationFrame(poll);
        cleanup = () => { running = false; };
      }
    },
  });
  cleanup();
  capturing = '';
  if (!result) return;
  if (result.clear) clearBinding(actionKey, device);
  else assign(actionKey, device, result.value);
}

function shortName(id) {
  return (id || 'gamepad').replace(/\s*\((?:STANDARD GAMEPAD|XInput)[^)]*\)\s*/gi, ' ').replace(/\s+/g, ' ').trim() || 'gamepad';
}

// ---- Live check --------------------------------------------------------------------------------------------

function live() {
  frame = requestAnimationFrame(live);
  if (!section || capturing) return;
  const pad = firstPad();
  const id = pad?.id ?? '';
  if (id !== lastPadId) {
    lastPadId = id;
    renderStatus();
  }
  const held = padElements(pad);
  for (const { key } of ROWS) {
    const binding = bindings[key];
    if (!binding) continue;
    const active = binding.keys.some((item) => keysDown.has(item.toLowerCase()))
      || (key === FF.key
        ? binding.pad.length > 0 && binding.pad.every((item) => held.has(item))
        : binding.pad.some((item) => held.has(item) || (!/^[+-]/.test(item) && (held.has(`+${item}`) || held.has(`-${item}`)))));
    for (const element of section.querySelectorAll(`[data-live="${key}"]`)) element.classList.toggle('is-live', active);
  }
}

function onKeyDown(event) {
  if (capturing) return;
  const key = keyFromCode(event.code);
  if (key) keysDown.add(key.toLowerCase());
}
function onKeyUp(event) {
  const key = keyFromCode(event.code);
  if (key) keysDown.delete(key.toLowerCase());
}
function onBlur() {
  keysDown.clear();
}
function onMouseDown(event) {
  const button = mouseFromEvent(event);
  if (button && !capturing) keysDown.add(button.toLowerCase());
}
function onMouseUp(event) {
  const button = mouseFromEvent(event);
  if (button) keysDown.delete(button.toLowerCase());
}

export function showControls() {
  cancelAnimationFrame(frame);
  frame = requestAnimationFrame(live);
  window.addEventListener('keydown', onKeyDown);
  window.addEventListener('keyup', onKeyUp);
  window.addEventListener('mousedown', onMouseDown);
  window.addEventListener('mouseup', onMouseUp);
  window.addEventListener('blur', onBlur);
}

export function hideControls() {
  cancelAnimationFrame(frame);
  window.removeEventListener('keydown', onKeyDown);
  window.removeEventListener('keyup', onKeyUp);
  window.removeEventListener('mousedown', onMouseDown);
  window.removeEventListener('mouseup', onMouseUp);
  window.removeEventListener('blur', onBlur);
  keysDown.clear();
}

// ---- Page --------------------------------------------------------------------------------------------------

function focusRow(actionKey) {
  const row = section?.querySelector(`#bind-${actionKey}`);
  if (!row) return;
  row.scrollIntoView({ block: 'center', behavior: 'smooth' });
  row.classList.remove('is-flash');
  void row.offsetWidth;
  row.classList.add('is-flash');
}

function mapKey(actionKey, text, extra = '') {
  const action = actionOf(actionKey);
  const bound = bindings[actionKey].keys.length + bindings[actionKey].pad.length + bindings[actionKey].other.length > 0;
  return h('button', {
    class: `key ${extra} ${bound ? '' : 'is-unbound'}`, type: 'button', 'data-live': actionKey,
    'data-face': action.face ? actionKey : null, 'aria-label': `${action.label}${bound ? '' : ' (unbound)'}`,
    title: action.label, onclick: () => focusRow(actionKey),
  }, text);
}

function padMap() {
  const stick = (side) => {
    const prefix = side === 'left' ? 'L' : 'R';
    return h('div', { class: `padmap__group padmap__${side}stick` },
      h('div', { class: 'padmap__cross' },
        mapKey(`${prefix}Up`, '↑', 'key--round'), mapKey(`${prefix}Right`, '→', 'key--round'),
        mapKey(`${prefix}Down`, '↓', 'key--round'), mapKey(`${prefix}Left`, '←', 'key--round'),
        mapKey(`${prefix}3`, `${prefix}3`, 'key--stick')),
      h('div', { class: 'padmap__stick-label' }, `${side === 'left' ? 'Left' : 'Right'} stick`));
  };
  return h('div', { class: 'padmap', 'aria-label': 'PS2 pad: pick a control to find its row' },
    h('div', { class: 'padmap__top' },
      h('div', { class: 'padmap__shoulders' }, mapKey('L2', 'L2', 'key--bumper'), mapKey('L1', 'L1', 'key--bumper')),
      h('div', { class: 'padmap__shoulders' }, mapKey('R1', 'R1', 'key--bumper'), mapKey('R2', 'R2', 'key--bumper'))),
    h('div', { class: 'padmap__body' },
      h('div', { class: 'padmap__cross padmap__dpad' },
        mapKey('Up', '↑'), mapKey('Right', '→'), mapKey('Down', '↓'), mapKey('Left', '←')),
      stick('left'),
      h('div', { class: 'padmap__middle' }, mapKey('Select', 'SELECT', 'key--wide'), mapKey('Start', 'START', 'key--wide')),
      stick('right'),
      h('div', { class: 'padmap__cross padmap__face' },
        mapKey('Triangle', icon('face-triangle', 'icon--sm'), 'key--round key--face'),
        mapKey('Circle', icon('face-circle', 'icon--sm'), 'key--round key--face'),
        mapKey('Cross', icon('face-cross', 'icon--sm'), 'key--round key--face'),
        mapKey('Square', icon('face-square', 'icon--sm'), 'key--round key--face'))),
    h('ul', { class: 'padmap__legend' },
      h('li', {}, h('span', { class: 'swatch swatch--live' }), 'pressed now'),
      h('li', {}, h('span', { class: 'swatch swatch--unbound' }), 'nothing bound'),
      h('li', {}, 'Pick a control to jump to its row')));
}

function caps(actionKey, device) {
  const binding = bindings[actionKey];
  const family = padFamily(firstPad());
  if (actionKey === FF.key && device === 'pad' && binding.pad.length === 2)
    return [h('span', { class: 'cap cap--pad cap--pair' }, binding.pad.map((item) => padLabel(item, family)).join(' + '))];
  const items = device === 'pad'
    ? binding.pad.map((item) => h('span', { class: 'cap cap--pad' }, padLabel(item, family)))
    : [...binding.keys.map((item) => h('span', { class: 'cap' }, keyLabel(item))),
      ...binding.other.map((item) => h('span', { class: 'cap cap--other', title: item }, item))];
  return items.length ? items : [h('span', { class: 'bind__none' }, 'Not set')];
}

function bindCell(actionKey, device) {
  const action = actionOf(actionKey);
  const bound = device === 'pad' ? bindings[actionKey].pad.length > 0 : bindings[actionKey].keys.length > 0;
  const deviceName = device === 'pad' ? 'gamepad' : 'keyboard';
  return h('div', {
    class: 'bind', role: 'button', tabindex: '0', 'aria-label': `${action.label}, ${deviceName}: change`,
    onclick: () => capture(actionKey, device),
    onkeydown: (event) => {
      if (event.target === event.currentTarget && (event.key === 'Enter' || event.key === ' ')) {
        event.preventDefault();
        capture(actionKey, device);
      }
    },
  },
  h('span', { class: 'bind__caps' }, caps(actionKey, device)),
  bound ? h('button', {
    class: 'icon-button icon-button--small bind__clear', type: 'button', 'aria-label': `Clear the ${deviceName} binding of ${action.label}`,
    title: 'Clear', onclick: (event) => {
      event.stopPropagation();
      clearBinding(actionKey, device);
    },
  }, icon('close')) : null);
}

function table() {
  const rows = [fastForwardRow()];
  let group = '';
  for (const action of ACTIONS) {
    if (action.group !== group) {
      group = action.group;
      rows.push(h('div', { class: 'bindings__group' }, group));
    }
    rows.push(h('div', { class: 'binding', id: `bind-${action.key}`, 'data-live': action.key },
      h('div', { class: 'binding__action' },
        h('span', {
          class: `binding__glyph ${action.glyph.length > 2 ? 'binding__glyph--text' : ''}`,
          'data-face': action.face ? action.key : null, 'aria-hidden': 'true',
        }, action.face ? icon(`face-${action.key.toLowerCase()}`, 'icon--sm') : action.glyph),
        action.label),
      bindCell(action.key, 'pad'),
      bindCell(action.key, 'keyboard'),
      h('button', {
        class: 'icon-button icon-button--small', type: 'button', 'data-action': 'default',
        'aria-label': `Default for ${action.label}`, title: 'Default', onclick: () => resetAction(action.key),
      }, icon('reset'))));
  }
  return h('div', { class: 'card bindings' },
    h('div', { class: 'bindings__head' },
      h('span', {}, 'Control'),
      h('span', {}, icon('gamepad', 'icon--sm'), 'Gamepad'),
      h('span', {}, icon('keyboard', 'icon--sm'), 'Keyboard'),
      h('span', {})),
    rows);
}

function renderStatus() {
  const element = section?.querySelector('#pad-status');
  if (!element) return;
  const pad = firstPad();
  element.classList.toggle('is-connected', Boolean(pad));
  clear(element).append(icon('gamepad'),
    h('span', {}, pad ? `${shortName(pad.id)}: press a button to see it light up.`
      : 'No gamepad seen yet: press a button on it. The game uses the first gamepad.'));
}

// The choice is marked in place: the page is not drawn again, so the scroll place and the focus stay.
function choices(key, options, current) {
  const buttons = options.map(([value, label]) => h('button', {
    class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(current === value),
    onclick: (event) => {
      for (const button of buttons) button.setAttribute('aria-checked', String(button === event.currentTarget));
      if (key === FF_MODE) version += 1;
      setSetting(key, value);
    },
  }, icon('check', 'icon--sm'), label));
  return h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': `label-${key}` }, buttons);
}

// How far the left stick goes before the game takes it, and the mouse on the world map.
function stickZone() {
  const key = 'Game.StickZone';
  const mouse = toggle('Input.MouseCamera');
  const speed = sliderRow('Input.MouseSpeed', 'Mouse speed', 'How fast the camera turns with the mouse.', { min: '5', max: '100', step: '5' },
    { kind: 'speed', fallback: '50', text: (value) => `${value}%`, disabled: !mouse.checked });
  mouse.addEventListener('change', () => {
    speed.classList.toggle('is-disabled', !mouse.checked);
    speed.querySelector('.slider').disabled = !mouse.checked;
  });
  return h('div', { class: 'card list stick-zone' },
    settingRow(key, 'Stick dead zone', 'Small lets characters react to a lighter push of the stick.',
      choices(key, [['original', 'Original'], ['small', 'Small']], state.settings[key] === 'small' ? 'small' : 'original')),
    settingRow('Input.MouseCamera', 'Mouse camera on the world map',
      'Click in the game window on the world map, then move the mouse to look around. Esc gives the pointer back.',
      mouse),
    speed);
}

function fastForwardRow() {
  const key = state.settings[FF_KEY] || FF_DEFAULTS[FF_KEY];
  const pad = state.settings[FF_PAD] || '';
  const mode = state.settings[FF_MODE]?.toLowerCase() === 'toggle' ? 'toggle' : 'hold';
  const binding = parseBinding(pad);
  if (binding.pad.length) binding.pad = binding.pad[0].split('+').map(fastPadName);
  if (key.toLowerCase() !== 'none') binding.keys.push(key);
  bindings[FF.key] = binding;
  const cell = (device, setting, element) => {
    const owner = element && bindingOwner(state.pad, element);
    return h('div', {}, bindCell(FF.key, device), overrideNote(setting),
      owner ? h('div', { class: 'override' }, `Used by ${owner.label}. Choose another.`) : null);
  };
  return h('div', { class: 'binding binding--choice', id: `bind-${FF.key}`, 'data-live': FF.key },
    h('div', {},
      h('div', { class: 'binding__action', id: `label-${FF_MODE}` }, FF.label),
      choices(FF_MODE, [['hold', 'Hold'], ['toggle', 'Toggle']], mode), overrideNote(FF_MODE)),
    cell('pad', FF_PAD, pad), cell('keyboard', FF_KEY, `Keyboard/${key}`),
    h('button', {
      class: 'icon-button icon-button--small', type: 'button', 'data-action': 'default',
      'aria-label': 'Default for Fast-forward', title: 'Default', onclick: () => resetAction(FF.key),
    }, icon('reset')));
}

// The keys the game window keeps for itself (input.js RESERVED): the player's first, then the ones for testing.
function gameKeys() {
  const row = (key, text) => h('li', { class: 'game-keys__row' }, h('span', { class: 'cap' }, key), h('span', {}, text));
  return h('section', { class: 'card game-keys', 'aria-labelledby': 'game-keys-title' },
    h('h2', { class: 'game-keys__title', id: 'game-keys-title' }, 'Keys of the game window'),
    h('p', { class: 'game-keys__lead' }, 'They always do the same thing, so they cannot be bound to a button.'),
    h('ul', { class: 'game-keys__list' },
      row('F1', 'Opens the port settings'), row('F2', 'Opens the in-game menu'), row('F3', 'Shows the frame rate'), row('F5', 'Saves a save state'),
      row('F6', 'Opens the dialogue log during a talk'), row('F9', 'Loads the save state'), row('F11', 'Switches full screen'), row('Esc', 'Lets go of the mouse')),
    h('div', { class: 'game-keys__sub' }, 'Testing keys'),
    h('ul', { class: 'game-keys__list game-keys__list--testing' },
      row('Shift + F1', 'A panel that shows what the game is doing'), row('F4', 'Reloads the patch files (.pnach)'),
      row('F8', 'Writes a test capture of about 32 MB into the game\'s folder')));
}

function render() {
  const unbound = ACTIONS.filter(({ key }) => bindings[key].keys.length + bindings[key].pad.length + bindings[key].other.length === 0).length;
  if (!section) return;
  clear(section).append(
    h('header', { class: 'banner banner--pad' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline' }, h('span', { class: 'serial' }, 'Player 1'), 'Keyboard and the first gamepad',
          unbound ? h('span', { class: 'chip chip--error' }, icon('warning'), `${unbound} not bound`) : null),
        h('h1', { id: 'controls-title' }, 'Controls'),
        h('p', { class: 'banner__lead' }, 'Pick a binding in the table, then press the key or the control.'),
        h('div', { class: 'pad-status', id: 'pad-status', role: 'status' })),
      h('button', { class: 'button button--outlined banner__corner', type: 'button', onclick: resetAll }, icon('reset'), 'Reset all'),
      padMap()),
    stickZone(),
    table(),
    gameKeys());
  renderStatus();
}

export function renderControls(element) {
  section = element;
  if (!bindings) load();
  render();
}
