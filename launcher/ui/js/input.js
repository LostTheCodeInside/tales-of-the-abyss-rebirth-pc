// Bindings in PCSX2's syntax (runtime/ps2xRuntime/src/lib/ps2_host_input.cpp): keyboard keys by the names the
// runtime knows, gamepad controls by SDL's names. KeyboardEvent.code and the Gamepad API's standard mapping are
// translated here; display names and the PS2 actions live here too.

// The PS2 pad's buttons and stick directions: toa.ini [Pad1] keys, grouped as the page shows them.
export const ACTIONS = [
  { group: 'Buttons', key: 'Cross', label: 'Cross', glyph: '✕', face: true },
  { group: 'Buttons', key: 'Circle', label: 'Circle', glyph: '○', face: true },
  { group: 'Buttons', key: 'Square', label: 'Square', glyph: '□', face: true },
  { group: 'Buttons', key: 'Triangle', label: 'Triangle', glyph: '△', face: true },
  { group: 'Buttons', key: 'Up', label: 'D-pad up', glyph: '↑' },
  { group: 'Buttons', key: 'Down', label: 'D-pad down', glyph: '↓' },
  { group: 'Buttons', key: 'Left', label: 'D-pad left', glyph: '←' },
  { group: 'Buttons', key: 'Right', label: 'D-pad right', glyph: '→' },
  { group: 'Buttons', key: 'L1', label: 'L1', glyph: 'L1' },
  { group: 'Buttons', key: 'L2', label: 'L2', glyph: 'L2' },
  { group: 'Buttons', key: 'R1', label: 'R1', glyph: 'R1' },
  { group: 'Buttons', key: 'R2', label: 'R2', glyph: 'R2' },
  { group: 'Buttons', key: 'Select', label: 'Select', glyph: 'SEL' },
  { group: 'Buttons', key: 'Start', label: 'Start', glyph: 'STA' },
  { group: 'Buttons', key: 'L3', label: 'L3 (press left stick)', glyph: 'L3' },
  { group: 'Buttons', key: 'R3', label: 'R3 (press right stick)', glyph: 'R3' },
  { group: 'Left stick', key: 'LUp', label: 'Left stick up', glyph: '↑' },
  { group: 'Left stick', key: 'LDown', label: 'Left stick down', glyph: '↓' },
  { group: 'Left stick', key: 'LLeft', label: 'Left stick left', glyph: '←' },
  { group: 'Left stick', key: 'LRight', label: 'Left stick right', glyph: '→' },
  { group: 'Right stick', key: 'RUp', label: 'Right stick up', glyph: '↑' },
  { group: 'Right stick', key: 'RDown', label: 'Right stick down', glyph: '↓' },
  { group: 'Right stick', key: 'RLeft', label: 'Right stick left', glyph: '←' },
  { group: 'Right stick', key: 'RRight', label: 'Right stick right', glyph: '→' },
];

// Keys toa.exe's window keeps for itself (ps2_runtime.cpp, ps2_host_input.cpp, the debug panel and the menu).
export const RESERVED = {
  F1: 'F1 opens the port settings',
  F2: 'F2 opens the in-game menu',
  F3: 'F3 shows the frame rate',
  F4: 'F4 reloads the patch files',
  F5: 'F5 is the quick save',
  F6: 'F6 opens the dialogue log',
  F8: 'F8 writes a test capture',
  F9: 'F9 is the quick load',
  F11: 'F11 switches full screen',
  Escape: 'Esc releases the mouse',
};

const NAMED_CODES = {
  Escape: 'Escape', Tab: 'Tab', Backspace: 'Backspace', Enter: 'Return', NumpadEnter: 'Keypad+Enter',
  Insert: 'Insert', Delete: 'Delete', Pause: 'Pause', Home: 'Home', End: 'End', PageUp: 'PageUp',
  PageDown: 'PageDown', ArrowLeft: 'Left', ArrowUp: 'Up', ArrowRight: 'Right', ArrowDown: 'Down',
  ShiftLeft: 'LeftShift', ShiftRight: 'RightShift', ControlLeft: 'LeftControl', ControlRight: 'RightControl',
  AltLeft: 'LeftAlt', AltRight: 'RightAlt', CapsLock: 'CapsLock', Space: 'Space', Comma: 'Comma', Minus: 'Minus',
  Period: 'Period', Slash: 'Slash', Semicolon: 'Semicolon', Equal: 'Equal', BracketLeft: 'BracketLeft',
  Backslash: 'Backslash', BracketRight: 'BracketRight', Quote: 'Apostrophe', Backquote: 'QuoteLeft',
  NumLock: 'NumLock', ScrollLock: 'ScrollLock', PrintScreen: 'Print', ContextMenu: 'Menu',
};

// KeyboardEvent.code -> the runtime's key name; null for keys it has no name for.
export function keyFromCode(code) {
  if (/^Key[A-Z]$/.test(code)) return code.slice(3);
  if (/^Digit[0-9]$/.test(code)) return code.slice(5);
  if (/^F([1-9]|1[0-2])$/.test(code)) return code;
  if (/^Numpad[0-9]$/.test(code)) return `Keypad+${code.slice(6)}`;
  return NAMED_CODES[code] ?? null;
}

const KEY_LABELS = {
  Up: '↑', Down: '↓', Left: '←', Right: '→', Return: 'Enter', 'Keypad+Enter': 'Num Enter', LeftShift: 'Left Shift',
  RightShift: 'Right Shift', LeftControl: 'Left Ctrl', RightControl: 'Right Ctrl', LeftAlt: 'Left Alt',
  RightAlt: 'Right Alt', Shift: 'Shift', Control: 'Ctrl', Alt: 'Alt', CapsLock: 'Caps Lock', PageUp: 'Page Up',
  PageDown: 'Page Down', Comma: ',', Minus: '-', Period: '.', Slash: '/', Semicolon: ';', Equal: '=',
  BracketLeft: '[', Backslash: '\\', BracketRight: ']', Apostrophe: "'", QuoteLeft: '`', Escape: 'Esc',
  NumLock: 'Num Lock', ScrollLock: 'Scroll Lock', Print: 'Print Screen', Backspace: 'Backspace',
  'Pointer-0/LeftButton': 'Left mouse button', 'Pointer-0/RightButton': 'Right mouse button', 'Pointer-0/MiddleButton': 'Middle mouse button',
};

// The mouse buttons stand beside the keys, by their whole binding. MouseEvent.button -> the binding; null for the side buttons.
const MOUSE_BUTTONS = ['Pointer-0/LeftButton', 'Pointer-0/MiddleButton', 'Pointer-0/RightButton'];
export function mouseFromEvent(event) { return MOUSE_BUTTONS[event.button] ?? null; }
export function mouseButton(text) {
  return MOUSE_BUTTONS.find((item) => item.toLowerCase() === text.toLowerCase());
}

export function keyLabel(name) {
  if (KEY_LABELS[name]) return KEY_LABELS[name];
  const lower = name.toLowerCase();
  for (const [key, label] of Object.entries(KEY_LABELS)) if (key.toLowerCase() === lower) return label;
  if (/^keypad\+[0-9]$/i.test(name)) return `Num ${name.slice(7)}`;
  if (name.length === 1) return name.toUpperCase();
  return name;
}

// The Gamepad API's standard mapping, by button index, as SDL names.
const STANDARD_BUTTONS = [
  'FaceSouth', 'FaceEast', 'FaceWest', 'FaceNorth', 'LeftShoulder', 'RightShoulder', '+LeftTrigger', '+RightTrigger',
  'Back', 'Start', 'LeftStick', 'RightStick', 'DPadUp', 'DPadDown', 'DPadLeft', 'DPadRight', 'Guide',
];
// Hand-written SDL names are case insensitive, while live button sets and labels use canonical case.
const FF_BUTTONS = [...STANDARD_BUTTONS.filter((name) => !name.startsWith('+')),
  'Misc1', 'Paddle1', 'Paddle2', 'Paddle3', 'Paddle4', 'Touchpad'];
export function fastPadName(value) {
  return FF_BUTTONS.find((name) => name.toLowerCase() === value.toLowerCase()) ?? value;
}

const STANDARD_AXES = ['LeftX', 'LeftY', 'RightX', 'RightY'];

// Which controls of a pad are held now: a Set of SDL names ("FaceSouth", "-LeftY").
export function padElements(pad, buttonsOnly = false) {
  const held = new Set();
  if (!pad) return held;
  pad.buttons.forEach((button, index) => {
    const name = STANDARD_BUTTONS[index];
    if (!name || (buttonsOnly && /^[+-]/.test(name))) return; // triggers are SDL axes
    if (button.pressed || button.value > 0.5) held.add(name);
  });
  if (buttonsOnly) return held;
  pad.axes.forEach((value, index) => {
    if (!STANDARD_AXES[index]) return;
    if (value < -0.55) held.add(`-${STANDARD_AXES[index]}`);
    if (value > 0.55) held.add(`+${STANDARD_AXES[index]}`);
  });
  return held;
}

// The pad the launcher program reads for a web view that cannot (Linux: "pad" events), in the same shape.
let hostPad = null;
export function setHostPad(pad) { hostPad = pad; }

export function firstPad() {
  return [...(navigator.getGamepads?.() ?? [])].find((pad) => pad && pad.connected) ?? hostPad;
}

// "ps" for Sony pads (labels ✕ ○ □ △, L1, ...), else "xbox" (A B X Y, LB, ...).
export function padFamily(pad) {
  return pad && /054c|playstation|dualsense|dualshock|wireless controller/i.test(pad.id) ? 'ps' : 'xbox';
}

const PAD_LABELS = {
  xbox: {
    FaceSouth: 'A', FaceEast: 'B', FaceWest: 'X', FaceNorth: 'Y', Back: 'View', Start: 'Menu', Guide: 'Xbox',
    LeftShoulder: 'LB', RightShoulder: 'RB', LeftTrigger: 'LT', RightTrigger: 'RT', LeftStick: 'LS', RightStick: 'RS',
  },
  ps: {
    FaceSouth: '✕', FaceEast: '○', FaceWest: '□', FaceNorth: '△', Back: 'Share', Start: 'Options', Guide: 'PS',
    LeftShoulder: 'L1', RightShoulder: 'R1', LeftTrigger: 'L2', RightTrigger: 'R2', LeftStick: 'L3', RightStick: 'R3',
  },
};
const ARROWS = { Up: '↑', Down: '↓', Left: '←', Right: '→' };

export function padLabel(element, family) {
  const labels = PAD_LABELS[family] ?? PAD_LABELS.xbox;
  const dpad = /^DPad(Up|Down|Left|Right)$/.exec(element);
  if (dpad) return `D-pad ${ARROWS[dpad[1]]}`;
  const axis = /^([+-]?)(Left|Right)(X|Y|Trigger)$/.exec(element);
  if (axis) {
    const [, sign, side, kind] = axis;
    if (kind === 'Trigger') return labels[`${side}Trigger`];
    const direction = kind === 'X' ? (sign === '-' ? '←' : sign === '+' ? '→' : '↔') : (sign === '-' ? '↑' : sign === '+' ? '↓' : '↕');
    return `${side === 'Left' ? 'L' : 'R'} stick ${direction}`;
  }
  if (/^Paddle[1-4]$/.test(element)) return `P${element.slice(6)}`;
  if (element === 'Misc1') return 'Capture';
  return labels[element] ?? element;
}

// "Keyboard/Down;SDL-0/FaceSouth" -> {keys: ['Down'], pad: ['FaceSouth'], device: 0, other: []}; chords ("a & b")
// stay as they are in other. The mouse buttons are in keys.
export function parseBinding(text) {
  const result = { keys: [], pad: [], device: 0, other: [] };
  for (const part of (text ?? '').split(';').map((item) => item.trim()).filter(Boolean)) {
    const keyboard = /^keyboard\/(.+)$/i.exec(part);
    const sdl = /^sdl-([0-7])\/(.+)$/i.exec(part);
    if (part.includes('&')) result.other.push(part);
    else if (keyboard) result.keys.push(keyboard[1]);
    else if (mouseButton(part)) result.keys.push(mouseButton(part));
    else if (sdl) {
      result.device = Number(sdl[1]);
      result.pad.push(sdl[2]);
    } else result.other.push(part);
  }
  return result;
}

export function formatBinding({ keys, pad, device, other }) {
  return [...keys.map((key) => (mouseButton(key) ? key : `Keyboard/${key}`)), ...pad.map((element) => `SDL-${device}/${element}`), ...other].join(';');
}

// A game binding wins even if the key or button is part of a chord.
export function bindingOwner(pad, element) {
  const canonical = (item) => item.trim().toLowerCase().replace(/^keyboard\/enter$/, 'keyboard/keypad+enter');
  const target = canonical(element);
  return ACTIONS.find(({ key }) => (pad[key] ?? '').split(/[;&]/).some((part) => canonical(part) === target));
}
