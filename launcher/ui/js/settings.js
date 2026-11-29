// The Settings page: toa.ini [Display], [Game] and [Audio]. Every change is written at once (app.js setSetting); toa.exe
// reads the file when it starts.
import { state, setSetting, rerender } from './app.js';
import { h, icon, clear, host } from './ui.js';

const SCALE_HINTS = { 1: 'PS2 resolution', 2: '≈ 720p', 3: '≈ 1080p', 4: '≈ 1440p', 5: '≈ 1800p', 6: '≈ 4K', 7: '≈ 2520p', 8: '≈ 5K' };
const ASPECTS = [['4:3', '4:3'], ['16:9', '16:9'], ['stretch', 'Fill window']];
const VSYNC = [['0', 'Off'], ['1', 'On'], ['2', 'Mailbox']];
const VSYNC_HINTS = {
  0: 'No waiting for the display: the lowest latency, but the picture can tear.',
  1: 'Waits for the display (FIFO): no tearing, a little more latency.',
  2: 'Shows the newest frame without waiting: no tearing and low latency. The default.',
};
// Two modes: a hand-written Mode=exclusive in toa.ini runs as borderless in the game (no exclusive path yet), so the page shows it as borderless.
const MODES = [['windowed', 'Windowed'], ['borderless', 'Borderless full screen']];
const MODE_HINTS = {
  windowed: 'A normal window. F11 switches to full screen in the game.',
  borderless: 'Starts in a borderless window the size of the screen. F11 switches back to a window.',
};
const BUTTON_ICONS = [['auto', 'Auto'], ['playstation', 'PlayStation'], ['xbox', 'Xbox'], ['keyboard', 'Keyboard']];
const BUTTON_ICON_HINTS = {
  auto: 'Prompts follow what you pressed last: key caps for the keyboard, Xbox letters for an Xbox pad, the original icons for any other pad.',
  playstation: 'The game\'s own button prompts.',
  xbox: 'Prompts show A, B, X, Y, LB, RB, LT, RT, View and Menu.',
  keyboard: 'Prompts show the keys bound on the Controls page.',
};
const ANISOTROPY = [['0', 'Off'], ['2', '2×'], ['4', '4×'], ['8', '8×'], ['16', '16×']];
// Environment variables that win over a setting (launcher.cpp kOverrides).
const OVERRIDES = {
  'Display.Scale': 'PS2X_GS_SCALE', 'Display.FrameRate': 'PS2X_FRAME_RATE', 'Display.Vsync': 'PS2X_PCSX2_VSYNC', 'Display.Aspect': 'PS2X_ASPECT',
  'Display.FXAA': 'PS2X_PCSX2_FXAA', 'Display.Anisotropy': 'PS2X_PCSX2_ANISOTROPY', 'Display.FpsCounter': 'PS2X_SHOW_FPS',
  'Display.NativeFXAA': 'PS2X_NATIVE_FXAA', 'Display.NativeAnisotropy': 'PS2X_NATIVE_ANISOTROPY', 'Display.NativePresentSharp': 'PS2X_NATIVE_PRESENT_SHARP',
  'Display.Renderer': 'PS2X_GS_RENDERER', 'Audio.Mute': 'PS2X_AUDIO_MUTE',
  'Game.SkipIntro': 'PS2X_SKIP_INTRO', 'Input.ButtonIcons': 'PS2X_BUTTON_ICONS', 'Audio.Interp': 'PS2X_SPU2_INTERP', 'Audio.AdxResample': 'PS2X_ADX_RESAMPLE',
};

// "Auto (monitor)": what the launcher window's monitor gives (launcher.cpp displayJson, src/display_auto.h: the same formulas as
// toa.exe, which reads the primary monitor).
function monitorInfo() { return state.init.display?.ok ? state.init.display : null; }
function monitorScale() { return monitorInfo()?.scale ?? 1; }
function monitorText() {
  const m = monitorInfo();
  if (!m) return null;
  const hz = Number(m.hz);
  return `${m.width}×${m.height} at ${Number.isInteger(hz) ? hz : hz.toFixed(1)} Hz`;
}
// The scale the preview and the summary show: the number in toa.ini, or the monitor's for "auto".
function effectiveScale() {
  const raw = state.settings['Display.Scale'] ?? 'auto';
  return raw === 'auto' ? monitorScale() : Number(raw);
}
let lastManualScale = null;

// Two buttons, "Auto (monitor)" and the manual mode, in the page's button group.
function autoGroup(key, isAuto, onManual, labels, disabled = false) {
  const button = (checked, label, onclick) => h('button', {
    class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(checked), disabled, onclick,
  }, icon('check', 'icon--sm'), label);
  return h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': `label-${key}` },
    button(isAuto, labels[0], () => { setSetting(key, 'auto'); rerender('settings'); }),
    button(!isAuto, labels[1], () => { onManual(); rerender('settings'); }));
}

// One radio button per [value, label]; like autoGroup, for a key with more than two choices.
function choiceGroup(key, current, choices, disabled = false) {
  return h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': `label-${key}` },
    ...choices.map(([value, label]) => h('button', {
      class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(current === value), disabled,
      onclick: () => { setSetting(key, value); rerender('settings'); },
    }, icon('check', 'icon--sm'), label)));
}

export function settingsSummary() {
  const s = state.settings;
  const aspect = ASPECTS.find(([value]) => value === s['Display.Aspect'])?.[1] ?? '4:3';
  const vsync = VSYNC.find(([value]) => value === s['Display.Vsync'])?.[1] ?? 'Mailbox';
  if (s['Display.Renderer'] === 'builtin') return ['Built-in renderer', aspect];
  const scale = s['Display.Scale'] === 'auto' ? `Auto ${monitorScale()}` : (s['Display.Scale'] ?? 1);
  // PCSX2 GS only by toa.ini: its vertical sync setting belongs to it
  if (s['Display.Renderer'] === 'pcsx2') return ['PCSX2 GS', `${scale}× resolution`, aspect, `VSync ${vsync.toLowerCase()}`];
  return [`${scale}× resolution`, aspect];
}

function overrideNote(...keys) {
  const variable = keys.map((key) => OVERRIDES[key]).find((name) => name && state.init.overrides?.includes(name));
  if (!variable) return null;
  return h('div', { class: 'override' }, `${variable} is set in your environment and wins over this setting.`);
}

function row(key, title, supporting, control, { disabled = false, extraClass = '' } = {}) {
  return h('div', { class: `row ${extraClass} ${disabled ? 'is-disabled' : ''}` },
    h('div', {},
      h('div', { class: 'row__title', id: `label-${key}` }, title),
      supporting ? h('div', { class: 'row__supporting' }, supporting) : null,
      overrideNote(key)),
    h('div', { class: 'row__control' }, control));
}

function toggle(key, disabled = false) {
  return h('input', {
    class: 'switch', type: 'checkbox', role: 'switch', 'aria-labelledby': `label-${key}`,
    checked: state.settings[key] === '1', disabled,
    onchange: (event) => { setSetting(key, event.target.checked ? '1' : '0'); paintPreview(); },
  });
}

function group(key, options, disabled = false, shown = state.settings[key]) {
  const current = shown;
  return h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': `label-${key}` },
    options.map(([value, label]) => h('button', {
      class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(current === value), disabled,
      onclick: () => {
        setSetting(key, value);
        rerender('settings');
      },
    }, icon('check', 'icon--sm'), label)));
}

function scaleRow(disabled) {
  const isAuto = state.settings['Display.Scale'] === 'auto';
  const value = effectiveScale();
  if (!isAuto) lastManualScale = value;
  const monitor = monitorText();
  const output = h('strong', {}, `${value}×`);
  const hint = h('span', { class: 'muted small' }, isAuto ? `Auto · ${monitor ?? 'monitor unknown'}` : SCALE_HINTS[value]);
  const slider = h('input', {
    class: 'slider', type: 'range', min: '1', max: '8', step: '1', value: String(value), disabled: disabled || isAuto,
    'aria-labelledby': 'label-Display.Scale', 'aria-valuetext': `${value} times, ${SCALE_HINTS[value]}`,
  });
  const paint = (current) => {
    slider.style.setProperty('--fill', `${((current - 1) / 7) * 100}%`);
    output.textContent = `${current}×`;
    hint.textContent = SCALE_HINTS[current];
  };
  slider.style.setProperty('--fill', `${((value - 1) / 7) * 100}%`);
  if (!isAuto) {
    slider.addEventListener('input', () => { paint(Number(slider.value)); paintPreview(Number(slider.value)); });
    slider.addEventListener('change', () => { lastManualScale = Number(slider.value); setSetting('Display.Scale', slider.value); });
  }
  const supporting = isAuto
    ? (monitor ? `Matches this window's monitor (${monitor}): the smallest step that is at least as tall as the screen.`
               : 'No monitor information on this system: the game uses 1×.')
    : 'How sharp the 3D picture is drawn. Each step costs GPU time.';
  return h('div', { class: `row row--slider ${disabled ? 'is-disabled' : ''}` },
    h('div', {},
      h('div', { class: 'row__title', id: 'label-Display.Scale' }, 'Internal resolution'),
      h('div', { class: 'row__supporting' }, supporting),
      overrideNote('Display.Scale')),
    h('div', { class: 'scale-value' }, output, hint),
    h('div', { class: 'auto-pick' }, autoGroup('Display.Scale', isAuto,
      () => setSetting('Display.Scale', String(lastManualScale ?? monitorScale())), ['Auto (monitor)', 'Manual'], disabled)),
    slider,
    h('div', { class: 'scale-ticks', 'aria-hidden': 'true' }, [1, 2, 3, 4, 5, 6, 7, 8].map((n) => h('span', {}, `${n}×`))));
}

// Frame rate: 60 (the game's own), 120 (in-between frames whatever the monitor reports) or Auto (monitor): 120 / 144 / 240
// when the monitor is that fast (finding 021).
function frameRateRow(disabled) {
  const current = state.settings['Display.FrameRate'] ?? '60';
  const isAuto = current === 'auto';
  const m = monitorInfo();
  let supporting = 'The game runs at 60. Auto adds in-between frames to match a faster monitor.';
  if (current === '120')
    supporting = 'The game shows 120 frames a second: one in-between frame after each of its own, on any monitor.';
  else if (isAuto)
    supporting = m ? `This window's monitor runs at ${monitorText().split(' at ')[1]}: the game uses ${m.frameRate === 60 ? '60 (no in-between frames)' : `${m.frameRate} frames a second`}.`
                   : 'No monitor information on this system: the game uses 60.';
  return row('Display.FrameRate', 'Frame rate', `${supporting} Experimental: in-between frames may show one-frame edge glitches.`,
    choiceGroup('Display.FrameRate', current, [['auto', 'Auto (monitor)'], ['60', '60'], ['120', '120']], disabled), { disabled });
}

// The native Vulkan renderer is the default (renderer-default-1128). On Windows the page offers it and PCSX2 GS (the Renderer
// row); the built-in GS, and on macOS PCSX2 GS too, are toa.ini's hidden option, shown as a note. Without a Renderer line the
// row shows Native Vulkan and nothing is written until a choice is picked.
const isPcsx2 = () => state.settings['Display.Renderer'] === 'pcsx2';
const isNative = () => (state.settings['Display.Renderer'] ?? 'native-vk') === 'native-vk';
// The FXAA and anisotropic rows follow the active renderer: PCSX2 GS has its own keys (FXAA on by default), the native renderer
// has its own (both off by default).
const fxaaKey = () => (isNative() ? 'Display.NativeFXAA' : 'Display.FXAA');
const anisotropyKey = () => (isNative() ? 'Display.NativeAnisotropy' : 'Display.Anisotropy');
const FILTERS_ONLY = 'Not with the built-in renderer.';
const NATIVE_ONLY = 'Only with Native Vulkan.';

const RENDERER_HINTS = {
  'native-vk': 'The port\'s own renderer. Without a usable Vulkan device the game starts with PCSX2 GS.',
  pcsx2: 'PCSX2\'s hardware renderer (pcsx2gs.dll, Direct3D 11), with its own vertical sync setting.',
};
function rendererRow() {
  if (!host.pcsx2) return null; // macOS: one renderer, no choice
  const current = state.settings['Display.Renderer'] ?? 'native-vk';
  return row('Display.Renderer', 'Renderer', RENDERER_HINTS[current] ?? 'Pick one to replace the renderer named in toa.ini.',
    choiceGroup('Display.Renderer', current, [['native-vk', 'Native Vulkan'], ['pcsx2', 'PCSX2 GS']]));
}

// A renderer the page does not offer comes from toa.ini only: one note (the page changes that line only through the row above).
const HIDDEN_RENDERERS = { pcsx2: 'PCSX2 GS', builtin: 'Built-in' };
function rendererNote() {
  const value = state.settings['Display.Renderer'];
  const name = HIDDEN_RENDERERS[value];
  if (!name || (value === 'pcsx2' && host.pcsx2)) return null;
  return h('div', { class: 'row' },
    h('div', {},
      h('div', { class: 'row__title', id: 'label-Display.RendererNote' }, `Renderer: ${name}`),
      h('div', { class: 'row__supporting' },
        `Set in toa.ini (Renderer=${value}). ${host.pcsx2 ? 'Pick a renderer above' : 'Remove that line'} to go back to the default renderer.`),
      host.pcsx2 ? null : overrideNote('Display.Renderer')));
}

// The picture preview in the page's banner: a 16:9 screen with the game's 4:3 picture in it. The wedge's stair
// steps get finer with the internal resolution and soften with FXAA; the circle turns into an ellipse when the
// aspect setting stretches the picture. It follows the slider while it is dragged.
const ASPECT_NOTES = { '4:3': 'bars at the sides', '16:9': 'stretched to 16:9', stretch: 'stretched to the window' };
let preview = null;

function stairs(steps) {
  const points = ['0% 100%'];
  for (let i = 0; i < steps; i += 1) {
    const y = 100 - ((i + 1) / steps) * 100;
    points.push(`${(i / steps) * 100}% ${y}%`, `${((i + 1) / steps) * 100}% ${y}%`);
  }
  points.push('100% 100%');
  return `polygon(${points.join(', ')})`;
}

function paintPreview(scale = effectiveScale()) {
  if (!preview) return;
  const builtin = state.settings['Display.Renderer'] === 'builtin';
  const pcsx2 = isPcsx2();
  const aspect = builtin ? '4:3' : (state.settings['Display.Aspect'] ?? '4:3');
  const shown = builtin ? 1 : scale;
  preview.wedge.style.clipPath = stairs(shown * 4);
  preview.root.classList.toggle('is-stretched', aspect !== '4:3');
  preview.root.classList.toggle('is-smooth', (pcsx2 || isNative()) && state.settings[fxaaKey()] === '1');
  preview.value.textContent = `${shown}×`;
  preview.hint.textContent = builtin ? 'Built-in renderer: PS2 resolution' : `${SCALE_HINTS[shown]} · ${aspect === 'stretch' ? 'Fill' : aspect}, ${ASPECT_NOTES[aspect]}`;
  preview.root.setAttribute('aria-label', `Picture preview: ${shown} times resolution, ${ASPECT_NOTES[aspect]}`);
}

function previewPanel() {
  const wedge = h('div', { class: 'preview__wedge' });
  const value = h('strong', {});
  const hint = h('span', {});
  const root = h('div', { class: 'preview', role: 'img' },
    h('div', { class: 'preview__screen' }, h('div', { class: 'preview__picture' }, wedge, h('div', { class: 'preview__dot' }))),
    h('div', { class: 'preview__caption' }, value, hint));
  preview = { root, wedge, value, hint };
  paintPreview();
  return root;
}

const SECTIONS = [['picture', 'Picture'], ['display', 'Display'], ['game', 'Game'], ['sound', 'Sound']];
function jumpTo(id) {
  document.getElementById(`settings-${id}`)?.scrollIntoView({ behavior: 'smooth', block: 'start' });
}

let savedTimer = 0;
document.addEventListener('settings-saved', () => {
  const status = document.getElementById('settings-saved');
  if (!status) return;
  status.hidden = false;
  clearTimeout(savedTimer);
  savedTimer = setTimeout(() => { status.hidden = true; }, 2500);
});

function buttonIconsRow() {
  const raw = state.settings['Input.ButtonIcons'];
  const current = BUTTON_ICONS.some(([value]) => value === raw) ? raw : 'playstation';
  return row('Input.ButtonIcons', 'Button icons', current === 'playstation' ? BUTTON_ICON_HINTS[current] : `${BUTTON_ICON_HINTS[current]} Sticks and the D-pad keep their icons.`,
    group('Input.ButtonIcons', BUTTON_ICONS, false, current));
}

export function renderSettings(section) {
  const builtin = state.settings['Display.Renderer'] === 'builtin';
  const filtersOn = isPcsx2() || isNative();
  const vsync = state.settings['Display.Vsync'] ?? '2';
  const rawMode = state.settings['Display.Mode'];
  const mode = rawMode === 'exclusive' ? 'borderless' : MODES.some(([value]) => value === rawMode) ? rawMode : 'windowed';
  clear(section).append(
    h('header', { class: 'banner' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline' }, h('span', { class: 'serial' }, 'toa.ini'), 'Saved as you change them · used at the next start',
          h('span', { class: 'chip chip--ok', id: 'settings-saved', hidden: true, role: 'status' }, icon('check'), 'Saved')),
        h('h1', { id: 'settings-title' }, 'Settings'),
        h('nav', { class: 'jump', 'aria-label': 'Sections' }, SECTIONS.map(([id, label]) =>
          h('button', { class: 'jump__item', type: 'button', onclick: () => jumpTo(id) }, label)))),
      previewPanel()),
    h('h2', { class: 'subheader', id: 'settings-picture' }, 'Picture'),
    h('div', { class: 'card list' },
      scaleRow(builtin),
      frameRateRow(builtin),
      row('Display.Aspect', 'Aspect ratio', 'The game draws 4:3. 16:9 and Fill window stretch it.',
        group('Display.Aspect', ASPECTS, builtin), { disabled: builtin }),
      row(fxaaKey(), 'Anti-aliasing (FXAA)', filtersOn ? 'Smooths jagged edges after the picture is drawn.' : FILTERS_ONLY,
        toggle(fxaaKey(), !filtersOn), { disabled: !filtersOn }),
      row(anisotropyKey(), 'Anisotropic filtering', filtersOn ? 'Keeps floors and walls sharp at a slant.' : FILTERS_ONLY,
        group(anisotropyKey(), ANISOTROPY, !filtersOn), { disabled: !filtersOn }),
      row('Display.NativePresentSharp', 'Sharp scaling', isNative()
        ? 'Scales the picture down to the window with a sharper filter.' : NATIVE_ONLY,
        toggle('Display.NativePresentSharp', !isNative()), { disabled: !isNative() })),
    h('h2', { class: 'subheader', id: 'settings-display' }, 'Display'),
    h('div', { class: 'card list' },
      rendererRow(),
      isPcsx2() ? row('Display.Vsync', 'Vertical sync', VSYNC_HINTS[vsync], group('Display.Vsync', VSYNC)) : null, // PCSX2 GS's own setting
      row('Display.Mode', 'Display mode', MODE_HINTS[mode], group('Display.Mode', MODES, false, mode)),
      row('Display.FpsCounter', 'Frame rate counter', 'F3 shows or hides it in the game.', toggle('Display.FpsCounter')),
      rendererNote()),
    h('h2', { class: 'subheader', id: 'settings-game' }, 'Game'),
    h('div', { class: 'card list' },
      row('Game.SkipIntro', 'Skip intro', 'Skips the publisher logos at start-up, and the opening movie when a save exists.',
        toggle('Game.SkipIntro')),
      buttonIconsRow()),
    h('h2', { class: 'subheader', id: 'settings-sound' }, 'Sound'),
    h('div', { class: 'card list' },
      row('Audio.Mute', 'Mute', 'The game runs without sound. Sound is always HD: resampled with a sinc filter.', toggle('Audio.Mute'))));
}
