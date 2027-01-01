// The Settings page: toa.ini [Display], [Game] and [Audio]. Every change is written at once (app.js setSetting); toa.exe
// reads the file when it starts.
import { state, setSetting, rerender, open } from './app.js';
import { call, on } from './bridge.js';
import { h, icon, clear, host, snackbar, dialog, paragraphs, plural } from './ui.js';
import { createModel, applyLine, applyStatus, describe } from './prebake.js';
import { parseBinding, keyLabel, mouseButton, padLabel, padFamily, firstPad } from './input.js';

const SCALE_HINTS = { 1: 'PS2 resolution', 2: '≈ 720p', 3: '≈ 1080p', 4: '≈ 1440p', 5: '≈ 1800p', 6: '≈ 4K', 7: '≈ 2520p', 8: '≈ 5K' };
const ASPECTS = [['4:3', '4:3'], ['16:9', '16:9'], ['stretch', 'Fill window']];
// Hor+ wide view (toa.exe PS2X_WIDESCREEN): the game shows more to the sides and sets the picture's shape itself, so Aspect ratio waits while it is on.
// [toa.ini value, text, the picture's ratio] (ps2_widescreen.h has the same modes: 21:9 is 2560x1080's 64:27, 43:18 is 3440x1440).
const WIDESCREENS = [['off', 'Off'], ['16:10', '16:10', 8 / 5], ['16:9', '16:9', 16 / 9], ['21:9', '21:9', 64 / 27], ['43:18', '3440×1440', 43 / 18], ['32:9', '32:9', 32 / 9]];
const WIDESCREEN_HINT = "Shows more of the world to the sides. Menus keep their size. Pick your screen's shape. Experimental.";
const jpDisc = () => state.disc?.release?.id === 'jp';
const wideMode = () => WIDESCREENS.find(([value, , ratio]) => ratio && value === state.settings['Display.Widescreen']);
const widescreenOn = () => Boolean(wideMode());
const VSYNC = [['0', 'Off'], ['1', 'On'], ['2', 'Fast']];
const VSYNC_HINTS = {
  0: 'Off. Quickest response, but the picture can tear.',
  1: 'On. No tearing, with a slightly slower response.',
  2: 'Fast. No tearing, with less delay than On. Recommended.',
};
// Two modes: a hand-written Mode=exclusive in toa.ini runs as borderless in the game (no exclusive path yet), so the page shows it as borderless.
const MODES = [['windowed', 'Windowed'], ['borderless', 'Borderless full screen']];
const MODE_HINTS = {
  windowed: 'A normal window. Press F11 in the game for full screen.',
  borderless: 'Fills the whole screen without a window frame. Press F11 in the game to go back to a window.',
};
const BUTTON_ICONS = [['auto', 'Auto'], ['playstation', 'PlayStation'], ['xbox', 'Xbox'], ['keyboard', 'Keyboard']];
const BUTTON_ICON_HINTS = {
  auto: 'Button prompts follow what you pressed last: keyboard keys, Xbox letters for an Xbox pad, the original PlayStation icons for any other pad.',
  playstation: 'The game\'s original PlayStation button prompts.',
  xbox: 'Prompts show the Xbox buttons: A, B, X, Y, LB, RB, LT, RT, View and Menu.',
  keyboard: 'Prompts show the keys you set on the Controls page.',
};
const TEX_FILTERS = [['off', 'Smooth'], ['cubic', 'Sharp']];
const TEX_UPSCALE = [['off', 'Off'], ['xbrz2', 'xBRZ'], ['hybrid2', 'Hybrid'], ['esrgan', 'AI']];
const TEX_UPSCALE_HINTS = {
  off: 'Textures stay as they were on the PS2.',
  xbrz2: 'Redraws textures at twice their size with clean, smooth edges.',
  hybrid2: 'xBRZ, but grainy textures like grass and stone stay soft, so they don\'t look painted.',
  esrgan: 'AI redraws almost every texture in much finer detail. That takes time, so the launcher prepares them ahead and keeps them on disk.',
};
const ANISOTROPY = [['0', 'Off'], ['2', '2×'], ['4', '4×'], ['8', '8×'], ['16', '16×']];
// Environment variables that win over a setting (launcher.cpp kOverrides).
const OVERRIDES = {
  'Game.ExtraArtes': 'PS2X_EXTRA_ARTES', 'Game.L2Switch': 'PS2X_L2_SWITCH', 'Game.StickZone': 'PS2X_STICK_ZONE', 'Game.Field60': 'PS2X_FIELD_60', 'Game.BattleSubs': 'PS2X_BATTLE_SUBS', 'Game.AutosaveIcon': 'TOA_AUTOSAVE_ICON',
  'Display.Scale': 'PS2X_GS_SCALE', 'Display.FrameRate': 'PS2X_FRAME_RATE', 'Display.Vsync': 'PS2X_PCSX2_VSYNC', 'Display.Aspect': 'PS2X_ASPECT', 'Display.Widescreen': 'PS2X_WIDESCREEN',
  'Display.FXAA': 'PS2X_PCSX2_FXAA', 'Display.Anisotropy': 'PS2X_PCSX2_ANISOTROPY', 'Display.FpsCounter': 'PS2X_SHOW_FPS',
  'Display.NativeAnisotropy': 'PS2X_NATIVE_ANISOTROPY', 'Display.NativeHdText': 'PS2X_NATIVE_HD_TEXT',
  'Display.NativeTexFilter': 'PS2X_NATIVE_TEX_FILTER', 'Display.NativeTexUpscale': 'PS2X_NATIVE_TEX_UPSCALE', 'Display.NativeTexCacheMB': 'PS2X_NATIVE_TEX_CACHE_MB',
  'Display.NativePresentSharp': 'PS2X_NATIVE_PRESENT_SHARP',
  'Display.TexturePack': 'PS2X_PCSX2_TEXTURES', 'Display.TexturePrecache': 'PS2X_PCSX2_TEXTURE_PRECACHE', 'Display.TextureDump': 'PS2X_PCSX2_TEXTURE_DUMP',
  'Display.Renderer': 'PS2X_GS_RENDERER', 'Audio.Mute': 'PS2X_AUDIO_MUTE',
  'Game.SkipIntro': 'PS2X_SKIP_INTRO', 'Input.ButtonIcons': 'PS2X_BUTTON_ICONS', 'Audio.Interp': 'PS2X_SPU2_INTERP', 'Audio.AdxResample': 'PS2X_ADX_RESAMPLE',
  'Audio.MusicVolume': 'PS2X_AUDIO_VOL_MUSIC', 'Audio.EffectsVolume': 'PS2X_AUDIO_VOL_EFFECTS', 'Audio.VoiceVolume': 'PS2X_AUDIO_VOL_VOICE',
  'Audio.MovieVolume': 'PS2X_AUDIO_VOL_MOVIE',
  'Input.FastForwardMode': 'PS2X_FF_MODE', 'Input.FastForwardKey': 'PS2X_FF_KEY', 'Input.FastForwardPad': 'PS2X_FF_PAD',
  'Input.MouseCamera': 'PS2X_MOUSE_CAMERA', 'Input.MouseSpeed': 'PS2X_MOUSE_SPEED',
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
    class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(checked), disabled,
    onclick: (event) => { noteAnchor(event.currentTarget); onclick(); },
  }, icon('check', 'icon--sm'), label);
  return h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': `label-${key}` },
    button(isAuto, labels[0], () => { setSetting(key, 'auto'); rerender('settings'); }),
    button(!isAuto, labels[1], () => { onManual(); rerender('settings'); }));
}

// Motion with a purpose (off under prefers-reduced-motion). The page is rebuilt on every change, so the motion
// is played after the rebuild: the new choice's fill grows in from the side of the old one, and the AI panel opens
// under Texture upscaling or closes back into it.
const EASE = 'cubic-bezier(0.2, 0, 0, 1)'; // M3 emphasized decelerate
const reduceMotion = () => matchMedia('(prefers-reduced-motion: reduce)').matches;
let slideFrom = null;
let hadPanel = null; // null until the page was drawn once: no motion on the first draw or when coming back
function noteSlide(key, button) {
  noteAnchor(button);
  const old = button.parentElement.querySelector('[aria-checked="true"]');
  const r = old && old !== button ? old.getBoundingClientRect() : null;
  slideFrom = r ? { key, x: r.left + r.width / 2 } : null;
}
function playMotion(section, oldPanel) {
  const panel = section.querySelector('.ai-panel');
  const before = hadPanel;
  hadPanel = Boolean(panel);
  const slide = slideFrom;
  slideFrom = null;
  if (reduceMotion() || !section.isConnected) return;
  if (slide) {
    const el = section.querySelector(`[aria-labelledby="label-${CSS.escape(slide.key)}"] [aria-checked="true"]`);
    if (el) {
      const r = el.getBoundingClientRect();
      const origin = `${slide.x < r.left + r.width / 2 ? 'left' : 'right'} center`;
      el.animate([{ transformOrigin: origin, transform: 'scaleX(0.35)', opacity: 0.5 }, { transformOrigin: origin, transform: 'none', opacity: 1 }],
        { pseudoElement: '::after', duration: 250, easing: EASE });
    }
  }
  const fold = (el, open) => {
    const height = `${el.offsetHeight}px`, margin = getComputedStyle(el).marginBottom;
    el.style.overflow = 'hidden';
    const closed = { height: '0px', marginBottom: '0px', opacity: 0 }, shown = { height, marginBottom: margin, opacity: 1 };
    return el.animate(open ? [closed, shown] : [shown, closed], { duration: open ? 300 : 200, easing: EASE });
  };
  if (panel && before === false) fold(panel, true).onfinish = () => { panel.style.overflow = ''; };
  else if (!panel && before && oldPanel) {
    const row = section.querySelector('[aria-labelledby="label-Display.NativeTexUpscale"]')?.closest('.row');
    if (!row) return;
    oldPanel.inert = true;
    oldPanel.setAttribute('aria-hidden', 'true');
    row.after(oldPanel);
    fold(oldPanel, false).onfinish = () => oldPanel.remove();
  }
}

// One radio button per [value, label]; like autoGroup, for a key with more than two choices.
function choiceGroup(key, current, choices, disabled = false) {
  return h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': `label-${key}` },
    ...choices.map(([value, label]) => h('button', {
      class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(current === value), disabled,
      onclick: (event) => { noteSlide(key, event.currentTarget); setSetting(key, value); rerender('settings'); },
    }, icon('check', 'icon--sm'), label)));
}

// The Play page's chips (launcher-play-chips-1202): one per setting as [toa.ini key, text], in the words of this page.
// Each opens this page at its row (focusSetting).
export function settingsSummary() {
  const s = state.settings;
  const renderer = s['Display.Renderer'] ?? 'native-vk';
  const aspect = ASPECTS.find(([value]) => value === s['Display.Aspect'])?.[1] ?? '4:3';
  const shape = widescreenOn() ? ['Display.Widescreen', `Widescreen ${wideMode()[1]}`] : ['Display.Aspect', aspect]; // widescreen sets the shape, so its chip stands in for Aspect
  const rawMode = s['Display.Mode'];
  const mode = MODES.find(([value]) => value === (rawMode === 'exclusive' ? 'borderless' : rawMode))?.[1] ?? 'Windowed';
  if (renderer === 'builtin') return [['Display.RendererNote', 'Built-in renderer'], shape, ['Display.Mode', mode]];
  const chips = [];
  if (host.pcsx2) chips.push(['Display.Renderer', renderer === 'pcsx2' ? 'PCSX2 GS' : 'Native Vulkan']); // macOS: no renderer choice
  else if (renderer === 'pcsx2') chips.push(['Display.RendererNote', 'PCSX2 GS']);
  const scale = s['Display.Scale'] === 'auto' ? `Auto ${monitorScale()}` : (s['Display.Scale'] ?? 1);
  chips.push(['Display.Scale', `${scale}× resolution`]);
  const rate = s['Display.FrameRate'] ?? 'auto';
  chips.push(['Display.FrameRate', rate === 'auto' ? `Auto ${monitorInfo()?.frameRate ?? 60} fps` : `${rate === '120' ? 120 : 60} fps`]);
  chips.push(shape, ['Display.Mode', mode]);
  const tex = renderer === 'native-vk' ? (TEX_UPSCALE.find(([value]) => value === s['Display.NativeTexUpscale'])?.[0] ?? 'off') : 'off';
  if (texPackShown()) loadTexPack();
  if (texPackShown() && s['Display.TexturePack'] !== '0' && texPack?.files > 0) chips.push(['Display.TexturePack', 'Texture pack']);
  else chips.push(['Display.NativeTexUpscale', tex === 'off' ? 'Original textures' : `${TEX_UPSCALE.find(([value]) => value === tex)[1]} textures`]);
  // PCSX2 GS only by toa.ini: its vertical sync setting belongs to it
  if (renderer === 'pcsx2') {
    const vsync = VSYNC.find(([value]) => value === s['Display.Vsync'])?.[1] ?? 'Fast';
    chips.push(['Display.Vsync', `VSync ${vsync.toLowerCase()}`]);
  }
  return chips;
}

// Scroll this page to a setting's row and put the focus on its control (the chosen option, else the first one).
export function focusSetting(key, tries = 30) {
  const label = state.page === 'settings' && document.getElementById(`label-${key}`);
  if (!label) {
    if (tries > 0) requestAnimationFrame(() => focusSetting(key, tries - 1));
    return;
  }
  const rowEl = label.closest('.row');
  const tab = rowEl.closest('[data-tab]');
  if (tab?.hidden) openTab(tab.dataset.tab);
  const target = rowEl.querySelector('[aria-checked="true"]:not(:disabled), input:not(:disabled), button:not(:disabled)') ?? rowEl;
  if (target === rowEl) rowEl.tabIndex = -1;
  rowEl.scrollIntoView({ block: 'center', behavior: reduceMotion() ? 'auto' : 'smooth' });
  target.focus({ preventScroll: true });
}

// The Native renderer reads its texture pack setting from PS2X_NATIVE_TEXTURE_PACK, PCSX2 GS from PS2X_PCSX2_TEXTURES.
const overrideName = (key) => (key === 'Display.TexturePack' && isNative() ? 'PS2X_NATIVE_TEXTURE_PACK' : OVERRIDES[key]);
export function overrideNote(...keys) {
  const variable = keys.map(overrideName).find((name) => name && state.init.overrides?.includes(name));
  if (!variable) return null;
  return h('div', { class: 'override' }, `${variable} is set in your environment and wins over this setting.`);
}

// variants: every text the description can show (launcher-anchor-1202). They are stacked in one grid cell and only the
// current one is visible, so the row keeps the height of the tallest and nothing moves when an option changes it.
function supportingText(supporting, variants) {
  if (!supporting) return null;
  if (!variants) return h('div', { class: 'row__supporting' }, supporting);
  const texts = [...new Set([supporting, ...variants])];
  return h('div', { class: 'row__supporting row__supporting--stack' },
    texts.map((text) => (text === supporting ? h('span', {}, text) : h('span', { class: 'is-reserve', 'aria-hidden': 'true' }, text))));
}

export function row(key, title, supporting, control, { disabled = false, extraClass = '', variants = null } = {}) {
  return h('div', { class: `row ${extraClass} ${disabled ? 'is-disabled' : ''}` },
    h('div', {},
      h('div', { class: 'row__title', id: `label-${key}` }, title),
      supportingText(supporting, variants),
      overrideNote(key)),
    h('div', { class: 'row__control' }, control));
}

export function toggle(key, disabled = false) {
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
      onclick: (event) => {
        noteSlide(key, event.currentTarget);
        setSetting(key, value);
        rerender('settings');
      },
    }, icon('check', 'icon--sm'), label)));
}

// What L3 and L1 are on the player's own controls (toa.ini [Pad1]): "L3 is F on your keyboard and LS on an Xbox gamepad."
function shoulderText(name, own) {
  const { keys, pad, other } = parseBinding(state.pad?.[name]);
  if (!keys.length && !pad.length && !other.length) return `${name} has no key or button yet: set one on the Controls page.`;
  const connected = firstPad(), family = padFamily(connected);
  const buttons = family === 'ps' ? pad.filter((item) => item !== own) : pad; // on a PlayStation pad it is the button itself
  const places = [];
  const board = keys.filter((item) => !mouseButton(item)), mouse = keys.filter(mouseButton);
  if (board.length) places.push(`${board.map(keyLabel).join(' or ')} on your keyboard`);
  if (mouse.length) places.push(`the ${mouse.map((item) => keyLabel(item).toLowerCase()).join(' or the ')}`);
  if (buttons.length) places.push(`${buttons.map((item) => padLabel(item, family)).join(' or ')} on ${connected ? 'your' : 'an Xbox'} gamepad`);
  return places.length ? `${name} is ${places.join(' and ')}.` : '';
}
function extraArtesRow() {
  return row('Game.ExtraArtes', 'Second artes page',
    ['In the artes menu, press L3 to open a second page of artes and shortcuts. In battle, hold L1 to use it.',
      shoulderText('L3', 'LeftStick'), shoulderText('L1', 'LeftShoulder')].filter(Boolean).join(' '),
    toggle('Game.ExtraArtes'));
}
const L2_SWITCH = [['0', 'Off'], ['1', 'Previous and next'], ['2', 'One direction per character']];
const L2_SWITCH_HINTS = {
  0: 'Change the character you play in battle with L2 and the D-pad.',
  1: 'In battle, hold L2 and press left or right on the D-pad to play as the previous or next character.',
  2: 'In battle, hold L2 and press up, right, down or left on the D-pad: first, second, third or fourth character of your party.',
};
function l2SwitchRow() {
  const value = L2_SWITCH_HINTS[state.settings['Game.L2Switch']] ? state.settings['Game.L2Switch'] : '0';
  const text = (mode) => [L2_SWITCH_HINTS[mode], 'You need the Moon Selector, as in the battle menu.',
    mode === '0' ? '' : `If free run is on L2 in the game's button settings, ${mode === '2' ? 'steer it with the left stick.'
      : 'left and right on the D-pad no longer steer it; the left stick still does.'}`, shoulderText('L2', '+LeftTrigger')].filter(Boolean).join(' ');
  return row('Game.L2Switch', 'Quick character switch', text(value), group('Game.L2Switch', L2_SWITCH, false, value),
    { extraClass: 'row--wide-control', variants: L2_SWITCH.map(([mode]) => text(mode)) });
}

const BATTLE_SUBS = [['0', 'Off'], ['1', 'Mystic Artes and victory'], ['2', 'All']];
const BATTLE_SUBS_HINTS = {
  0: 'No text for the voices in battle, as in the original game.',
  1: 'Shows text for the voices of Mystic Artes and after a won battle. The original game has none.',
  2: 'Shows text for all of these voices in battle: artes, Mystic Artes, talks and victories. The original game has none.',
};
function battleSubsRow() {
  const value = BATTLE_SUBS_HINTS[state.settings['Game.BattleSubs']] ? state.settings['Game.BattleSubs'] : '1';
  return row('Game.BattleSubs', 'Battle subtitles', BATTLE_SUBS_HINTS[value], group('Game.BattleSubs', BATTLE_SUBS, false, value),
    { variants: Object.values(BATTLE_SUBS_HINTS) });
}

// A slider over the row's whole width, its value beside the title. range: the input's min, max and step.
export function sliderRow(key, title, supporting, range, { kind, fallback, text, disabled = false }) {
  const min = Number(range.min), max = Number(range.max);
  const stored = Number.parseInt(state.settings[key] ?? fallback, 10);
  const value = Number.isFinite(stored) ? Math.min(max, Math.max(min, stored)) : Number(fallback);
  const output = h('strong', {}, text(value));
  const slider = h('input', { class: 'slider', type: 'range', ...range, value: String(value), disabled, 'aria-labelledby': `label-${key}` });
  const paint = (current) => {
    slider.style.setProperty('--fill', `${((current - min) / (max - min)) * 100}%`);
    output.textContent = text(current);
    slider.setAttribute('aria-valuetext', text(current).replace('%', ' percent').toLowerCase());
  };
  paint(value);
  slider.addEventListener('input', () => paint(Number(slider.value)));
  slider.addEventListener('change', () => setSetting(key, slider.value));
  return h('div', { class: `row row--slider row--${kind} ${disabled ? 'is-disabled' : ''}` },
    h('div', {},
      h('div', { class: 'row__title', id: `label-${key}` }, title),
      supportingText(supporting),
      overrideNote(key)),
    h('div', { class: 'scale-value volume-value' }, output),
    slider);
}

// Volume per class (audio-vol-1214): 0-100 in steps of 5, 100 = the sound as without the setting. Mute wins over all four.
function volumeRow(key, title, supporting) {
  return sliderRow(key, title, supporting, { min: '0', max: '100', step: '5' },
    { kind: 'volume', fallback: '100', text: (value) => (value === 0 ? 'Off' : `${value}%`), disabled: state.settings['Audio.Mute'] === '1' });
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
  const autoText = monitor ? `Auto picks the lowest step that fills this monitor (${monitor}).` : 'Couldn\'t read your monitor: the game uses 1×.';
  const manualText = 'How detailed the 3D picture is. 1× is what the PS2 drew; each step up looks sharper and asks more of your graphics card.';
  const supporting = isAuto ? autoText : manualText;
  return h('div', { class: `row row--slider ${disabled ? 'is-disabled' : ''}` },
    h('div', {},
      h('div', { class: 'row__title', id: 'label-Display.Scale' }, 'Internal resolution'),
      supportingText(supporting, [autoText, manualText]),
      overrideNote('Display.Scale')),
    h('div', { class: 'scale-value' }, output, hint),
    h('div', { class: 'auto-pick' }, autoGroup('Display.Scale', isAuto,
      () => setSetting('Display.Scale', String(lastManualScale ?? monitorScale())), ['Auto (monitor)', 'Manual'], disabled)),
    slider,
    h('div', { class: 'scale-ticks', 'aria-hidden': 'true' }, [1, 2, 3, 4, 5, 6, 7, 8].map((n) => h('span', {}, `${n}×`))));
}

// Frame rate: 60 (the game's own), 120 (in-between frames whatever the monitor reports) or Auto (monitor): 120 / 144 / 240
// when the monitor is that fast (finding 021).
function frameRateText(current) {
  const isAuto = current === 'auto';
  const m = monitorInfo();
  let supporting = 'The game itself runs at 60 frames a second. Auto adds in-between frames so motion looks smoother on a faster monitor.';
  if (current === '120')
    supporting = 'Shows 120 frames a second by adding one in-between frame after each real one. Works on any monitor.';
  else if (isAuto)
    supporting = !m ? 'Couldn\'t read your monitor: the game uses 60.'
      : m.frameRate === 60 ? 'This monitor runs at 60: the game shows 60, with no in-between frames.'
      : `This monitor runs at ${monitorText().split(' at ')[1]}: the game shows ${m.frameRate} frames a second.`;
  const between = current === '120' || (isAuto && m && m.frameRate !== 60);
  return between ? `${supporting} Experimental: thin edges may flicker for a single frame.` : supporting;
}
function frameRateRow(disabled) {
  const current = state.settings['Display.FrameRate'] ?? 'auto';
  return row('Display.FrameRate', 'Frame rate', frameRateText(current),
    choiceGroup('Display.FrameRate', current, [['auto', 'Auto (monitor)'], ['60', '60'], ['120', '120']], disabled),
    { disabled, variants: ['auto', '60', '120'].map(frameRateText) });
}

// The native Vulkan renderer is the default (renderer-default-1128). On Windows the page offers it and PCSX2 GS (the Renderer
// row); the built-in GS, and on macOS PCSX2 GS too, are toa.ini's hidden option, shown as a note. Without a Renderer line the
// row shows Native Vulkan and nothing is written until a choice is picked.
const isPcsx2 = () => state.settings['Display.Renderer'] === 'pcsx2';
const isNative = () => (state.settings['Display.Renderer'] ?? 'native-vk') === 'native-vk';
// The anisotropic row follows the active renderer, which each have a key of their own (off by default). The FXAA row is PCSX2 GS's:
// the native renderer always smooths edges.
const anisotropyKey = () => (isNative() ? 'Display.NativeAnisotropy' : 'Display.Anisotropy');
const FILTERS_ONLY = 'Not available with the built-in renderer.';
const NATIVE_ONLY = 'Needs the Native Vulkan renderer.';

const RENDERER_HINTS = {
  'native-vk': 'The port\'s own renderer. Recommended. If your graphics card can\'t run it, the game switches to PCSX2 GS by itself.',
  pcsx2: 'The renderer from the PCSX2 emulator (Direct3D 11). Most options on this page need Native Vulkan.',
};
function rendererRow() {
  if (!host.pcsx2) return null; // macOS: one renderer, no choice
  const current = state.settings['Display.Renderer'] ?? 'native-vk';
  return row('Display.Renderer', 'Renderer', RENDERER_HINTS[current] ?? 'Pick one to replace the renderer named in toa.ini.',
    choiceGroup('Display.Renderer', current, [['native-vk', 'Native Vulkan'], ['pcsx2', 'PCSX2 GS']]), { variants: Object.values(RENDERER_HINTS) });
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
// Widescreen in the preview: picture width at the 4:3 picture's height (140 px), fitted into the screen's 252 px inside.
const wideNote = (wide) => (wide === '16:10' ? 'side bars on a 16:9 screen'
  : wide === '16:9' ? 'fills a 16:9 screen' : 'letterboxed on a 16:9 screen');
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
  const aspect = builtin || widescreenOn() ? '4:3' : (state.settings['Display.Aspect'] ?? '4:3'); // widescreen: no stretch
  const shown = builtin ? 1 : scale;
  preview.wedge.style.clipPath = stairs(shown * 4);
  preview.root.classList.toggle('is-stretched', aspect !== '4:3');
  const wide = wideMode()?.[1] ?? null;
  const wideText = wide?.includes(':') ? `Widescreen ${wide}` : wide; // 3440×1440 says it by itself, and the line stays one line
  preview.root.classList.toggle('is-wide', Boolean(wide));
  if (wide) {
    const width = 140 * wideMode()[2];
    preview.root.style.setProperty('--ws-w', `${width}px`);
    preview.root.style.setProperty('--ws-side', `${(width - 188) / 2}px`);
    preview.root.style.setProperty('--ws-k', String(Math.min(1, 252 / width)));
  }
  preview.root.classList.toggle('is-smooth', isNative() || (pcsx2 && state.settings['Display.FXAA'] === '1'));
  preview.value.textContent = `${shown}×`;
  preview.hint.textContent = builtin ? `Built-in renderer: PS2 resolution${wide ? ` · ${wideText}` : ''}`
    : wide ? `${SCALE_HINTS[shown]} · ${wideText}, ${wideNote(wide)}` : `${SCALE_HINTS[shown]} · ${aspect === 'stretch' ? 'Fill' : aspect}, ${ASPECT_NOTES[aspect]}`;
  preview.root.setAttribute('aria-label', `Picture preview: ${shown} times resolution, ${wide ? `widescreen ${wide}, ${wideNote(wide)}` : ASPECT_NOTES[aspect]}`);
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

const SECTIONS = [['screen', 'Screen'], ['graphics', 'Graphics'], ['game', 'Game'], ['sound', 'Sound']];
let openSection = 'screen'; // the tab shown; kept while the launcher runs
// One Settings card: a header (title + one supporting line) and its rows.
// Only the open tab's card is shown.
function card(id, title, line, ...rows) {
  const items = rows.flat().filter(Boolean);
  if (!items.some((item) => !item.classList.contains('list__subheader'))) return document.createDocumentFragment();
  const part = document.createDocumentFragment();
  part.append(h('header', { class: 'card-header', id: `settings-${id}`, 'data-tab': id, hidden: id !== openSection },
      h('h2', { class: 'subheader' }, title), line ? h('p', { class: 'card-header__line' }, line) : null),
    h('div', { class: 'card list', 'data-tab': id, hidden: id !== openSection }, items));
  return part;
}
function openTab(id) {
  openSection = id;
  for (const part of document.querySelectorAll('#page-settings > [data-tab]')) part.hidden = part.dataset.tab !== id;
  for (const tab of document.querySelectorAll('.side-tabs__item')) {
    if (tab.dataset.section === id) tab.setAttribute('aria-current', 'true');
    else tab.removeAttribute('aria-current');
  }
  // a tab opens at its first row: back up when the page was scrolled past the tabs
  const pane = document.getElementById('pane'), banner = document.querySelector('#page-settings > .banner');
  if (pane && banner) pane.scrollTop = Math.min(pane.scrollTop, Math.max(0, pane.scrollTop + banner.getBoundingClientRect().bottom - pane.getBoundingClientRect().top));
}

let savedTimer = 0;
document.addEventListener('settings-saved', () => {
  const status = document.getElementById('settings-saved');
  if (!status) return;
  // a fixed slot: only opacity / visibility change (no layout shift); the hidden live text carries the announcement
  const live = document.getElementById('settings-saved-live');
  status.classList.add('is-shown');
  if (live) live.textContent = 'Saved';
  clearTimeout(savedTimer);
  savedTimer = setTimeout(() => { status.classList.remove('is-shown'); if (live) live.textContent = ''; }, 2500);
});

// Prepare AI textures: the launcher bakes the AI copies of the disc's textures ahead of play (toa.exe
// --prebake-textures, launcher.cpp) while its window is open, never beside the game. The row follows the bake's lines in
// place (no page rebuild, so focus and scrolling stay); Pause is kept in toa.ini [Launcher] PrebakePaused.
const bake = createModel();
let bakeRow = null;

function paintBake() {
  if (!bakeRow) return;
  const view = describe(bake);
  const { root, text, detail, bar, button } = bakeRow;
  root.dataset.state = view.key;
  if (text.textContent !== view.text) text.textContent = view.text;
  if (detail.textContent !== view.detail) detail.textContent = view.detail;
  bar.hidden = view.bar === undefined;
  if (typeof view.bar === 'number') {
    bar.className = 'progress progress--value';
    bar.style.setProperty('--progress-value', `${view.bar}%`);
    bar.setAttribute('aria-valuenow', String(view.bar));
  } else {
    bar.className = 'progress';
    bar.removeAttribute('aria-valuenow');
  }
  bakeRow.action = view.action?.action ?? null;
  button.hidden = !view.action;
  if (view.action) {
    button.className = `button button--small ${view.action.style === 'tonal' ? 'button--tonal' : 'button--text'}`;
    if (button.textContent !== view.action.label) button.textContent = view.action.label;
  }
}

async function bakeAction() {
  const row = bakeRow;
  if (!row?.action) return;
  row.button.disabled = true;
  try {
    const result = await call('prebake', { action: row.action });
    if (result?.saved === false && result.error) snackbar(result.error);
  } catch (error) {
    snackbar(error.message);
  } finally {
    row.button.disabled = false;
  }
}

function prebakeRow() {
  if (!state.init.prebake) return null; // a launcher without the bake (macOS)
  if (!bake.loaded) applyStatus(bake, state.init.prebake);
  const text = h('div', { class: 'row__supporting' });
  const detail = h('div', { class: 'prebake__detail' });
  const bar = h('div', { class: 'progress', role: 'progressbar', 'aria-labelledby': 'label-Prebake', 'aria-valuemin': '0', 'aria-valuemax': '100' });
  const button = h('button', { class: 'button button--small button--text', type: 'button', onclick: bakeAction });
  const root = h('div', { class: 'row prebake', id: 'prebake-row' },
    h('div', {}, h('div', { class: 'row__title', id: 'label-Prebake' }, 'Prepare AI textures'), text, detail),
    h('div', { class: 'row__control' }, button),
    bar);
  bakeRow = { root, text, detail, bar, button, action: null };
  paintBake();
  return root;
}

on('prebake', (status) => {
  applyStatus(bake, status);
  paintBake();
});
on('prebakeLine', ({ run, line }) => {
  if (applyLine(bake, line, run)) paintBake();
});

// AI texture cache size (texcache-size-1203): toa.ini Display.NativeTexCacheMB, auto (not chosen yet) or 1024..65536 MB in whole GB (toa.exe passes it
// on as PS2X_NATIVE_TEX_CACHE_MB). 1 / 2 / 4 / 8 GB or Custom (a number of GB, saved on Enter or when the field loses focus).
// Not chosen yet: the button of the size that applies at this Scale is lit (cacheInfo's texDefaults, src/tex_cache_size.h), none until it is read.
// The line under it: what the cache takes now and the free space on its drive (cacheInfo, read when the page is drawn).
const CACHE_SIZES = [['1024', '1 GB'], ['2048', '2 GB'], ['4096', '4 GB'], ['8192', '8 GB']];
let cacheCustom = false;
let texInfo = null;
const gb = (bytes) => { const v = bytes / 2 ** 30; return `${v >= 10 || Number.isInteger(v) ? Math.round(v) : v.toFixed(1)} GB`; };
function cacheSizeRow() {
  const raw = state.settings['Display.NativeTexCacheMB'];
  const chosen = /^[1-9][0-9]{0,4}$/.test(raw ?? '') && +raw >= 1024 && +raw <= 65536;
  const mb = chosen ? +raw : texInfo?.texDefaults?.[Math.max(1, Math.min(8, effectiveScale())) - 1] ?? 2048;
  const preset = CACHE_SIZES.some(([value]) => +value === mb);
  const custom = cacheCustom || !preset;
  const pick = (value) => (event) => {
    noteSlide('Display.NativeTexCacheMB', event.currentTarget);
    cacheCustom = value === 'custom';
    if (value !== 'custom') setSetting('Display.NativeTexCacheMB', value);
    rerender('settings');
    if (value === 'custom') document.getElementById('cache-custom')?.focus();
  };
  const choices = h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': 'label-Display.NativeTexCacheMB' },
    ...[...CACHE_SIZES, ['custom', 'Custom']].map(([value, label]) => h('button', {
      class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(value === 'custom' ? custom : !custom && (chosen || !!texInfo) && +value === mb), onclick: pick(value),
    }, icon('check', 'icon--sm'), label)));
  const field = h('input', {
    class: 'field', id: 'cache-custom', type: 'number', min: '1', max: '64', step: '1', inputmode: 'numeric', value: String(Math.round(mb / 1024)),
    'aria-label': 'Cache size in GB', disabled: !custom,
  });
  field.addEventListener('change', () => {
    const n = Number(field.value);
    if (!Number.isInteger(n) || n < 1 || n > 64) {
      snackbar('Enter a whole number of GB from 1 to 64.');
      field.value = String(Math.round(mb / 1024));
      return;
    }
    setSetting('Display.NativeTexCacheMB', String(n * 1024));
    cacheCustom = !CACHE_SIZES.some(([value]) => +value === n * 1024);
    rerender('settings');
  });
  field.addEventListener('keydown', (event) => { if (event.key === 'Enter') field.blur(); });
  const usage = h('div', { class: 'cache-size__usage muted small', id: 'cache-usage' }, texInfo ? usageText(mb) : 'Reading the cache folder…');
  const warn = h('div', { class: 'cache-size__warn small', id: 'cache-warn', role: 'status' }, warnText(mb));
  if (!texInfo) call('cacheInfo', {}, 0).then((info) => {
    texInfo = info;
    if (!chosen && !cacheCustom && document.getElementById('cache-usage')) { rerender('settings'); return; }
    const u = document.getElementById('cache-usage'), w = document.getElementById('cache-warn');
    if (u) u.textContent = usageText(mb);
    if (w) w.textContent = warnText(mb);
  }).catch(() => {});
  return h('div', { class: 'row row--stacked cache-size' },
    h('div', {},
      h('div', { class: 'row__title', id: 'label-Display.NativeTexCacheMB' }, 'AI texture cache'),
      h('div', { class: 'row__supporting' },
        'How much disk space the prepared textures may take. Lower it and the oldest textures are removed the next time the game runs. Textures prepared before playing are the last to go.'),
      overrideNote('Display.NativeTexCacheMB')),
    h('div', { class: 'cache-size__pick' }, choices,
      h('label', { class: `cache-size__custom ${custom ? '' : 'is-off'}` }, field, h('span', {}, 'GB'))),
    usage, warn);
}
function usageText(mb) {
  if (!texInfo || texInfo.texBytes === undefined) return 'Reading the cache folder…';
  return `Uses ${gb(texInfo.texBytes)} now${texInfo.texFreeKnown ? ` · ${gb(texInfo.texFree)} free on this drive` : ''}`;
}
// Room for the cap = what the cache holds now + the free space; above that the drive fills first.
function warnText(mb) {
  if (!texInfo?.texFreeKnown) return '';
  return mb * 2 ** 20 > texInfo.texBytes + texInfo.texFree ? `This drive has less free space than ${gb(mb * 2 ** 20)}: the cache stops growing when the drive is full.` : '';
}

// Texture packs (texpack-ui-1208): PCSX2 GS and the Native renderer read replacement pictures from
// textures/SLUS-21386/replacements beside the game (toa.ini Display.TexturePack; PCSX2 GS only: TexturePrecache /
// TextureDump). The Mac launcher has no import yet. texPackInfo counts the .png / .dds files there (Linux: and
// whether this GS reads PNG at all); read when the row or the Play chips are drawn, at most every 5 s.
const texPackShown = () => (isPcsx2() || isNative()) && host.platform !== 'macos';
let texPack = null, texPackAt = 0, texPackBusy = false;
function loadTexPack() {
  if (texPackBusy || Date.now() - texPackAt < 5000) return;
  texPackBusy = true;
  call('texPackInfo', {}, 0).then((info) => {
    const changed = !texPack || texPack.files !== info.files || texPack.png !== info.png;
    texPack = info;
    showTexInterrupted();
    if (!changed) return;
    const count = document.getElementById('texpack-count'), png = document.getElementById('texpack-png');
    if (count) count.textContent = texPackCountText();
    if (png) png.textContent = texPackPngText();
    if (state.page === 'play') rerender('play');
  }).catch(() => {}).finally(() => { texPackAt = Date.now(); texPackBusy = false; });
}
const texPath = (leaf) => ['textures', state.disc?.release?.serial ?? 'SLUS-21386', leaf].join(host.sep);
function texPackCountText() {
  if (!texPack) return 'Reading the pack folder…';
  if (!texPack.files) return `No pack files yet in ${texPath('replacements')}.`;
  const n = texPack.files.toLocaleString('en-US');
  return `${texPack.capped ? 'At least ' : ''}${n} ${texPack.files === 1 ? 'file' : 'files'} in ${texPath('replacements')}.`;
}
function texPackPngText() {
  if (host.platform !== 'linux') return '';
  if (texPack?.png === 'no') return 'This build reads .dds pack files only: it has no PNG support.';
  if (texPack?.png === 'unknown') return 'A Linux build without PNG support reads .dds pack files only.';
  return '';
}
// Import Texture Pack: the launcher picks the .zip or folder and checks it (texImportPick keeps the plan on its side, so the
// page never sends a path), one confirm when files would be replaced, then texImportRun copies through a staging folder.
// While it copies the page polls texImportProgress for the "N of M files" line; Cancel stops it before anything in
// replacements changes. Once the launcher moves the files in (placing) the import finishes or is undone by itself, so
// Cancel goes away. Play stays off while it runs (state.texImporting; the launcher refuses Play then as well).
let texImporting = false, texImportNote = '', texImportRunning = false, texImportCancelled = false, texImportCount = null;
function setTexImportRunning(running) {
  texImportRunning = running;
  state.texImporting = running;
  showTexImportProgress();
  if (state.page === 'play') rerender('play');
}
function setTexImporting(busy) {
  texImporting = busy;
  const button = document.getElementById('texpack-import');
  if (!button) return;
  button.disabled = busy;
  button.lastChild.textContent = busy ? 'Importing…' : 'Import Texture Pack';
}
function texImportProgressText() {
  const p = texImportCount;
  if (p?.placing) return 'Moving the files into place…';
  if (texImportCancelled) return 'Cancelling…';
  if (!p?.filesTotal) return 'Importing…';
  return `Importing… ${p.files.toLocaleString()} of ${plural(p.filesTotal, 'file')}`;
}
function texImportProgress() {
  return h('div', { class: 'row__supporting texpack-progress', id: 'texpack-progress', role: 'status', hidden: !texImportRunning },
    h('span', { id: 'texpack-progress-text' }, texImportProgressText()),
    h('button', { class: 'button button--text button--small', type: 'button', id: 'texpack-cancel', disabled: texImportCancelled,
      hidden: !!texImportCount?.placing, onclick: cancelTexImport }, 'Cancel'));
}
function showTexImportProgress() {
  const box = document.getElementById('texpack-progress');
  if (!box) return;
  box.hidden = !texImportRunning;
  document.getElementById('texpack-progress-text').textContent = texImportProgressText();
  const cancel = document.getElementById('texpack-cancel');
  cancel.disabled = texImportCancelled;
  cancel.hidden = !!texImportCount?.placing;
}
function cancelTexImport() {
  if (!texImportRunning || texImportCancelled || texImportCount?.placing) return;
  texImportCancelled = true;
  showTexImportProgress();
  call('texImportCancel').catch(() => {});
}
async function importTexPack() {
  if (texImporting) return;
  const kind = await dialog({
    title: 'Import Texture Pack',
    iconName: 'download',
    body: paragraphs('Choose a .zip file or a folder with the pack\'s .png and .dds files.',
      `They are copied into ${texPath('replacements')}, keeping their subfolders. Other files are left out.`),
    actions: [
      { label: 'Cancel', value: null },
      { label: 'Folder', value: 'folder' },
      { label: '.zip file', value: 'zip', kind: 'filled', autofocus: true },
    ],
    dismissValue: null,
  });
  if (!kind) return;
  setTexImporting(true);
  try {
    const plan = await call('texImportPick', { kind }, 0);
    if (plan?.cancelled) return;
    if (plan.replace > 0) {
      const replace = await dialog({
        title: 'Replace files?',
        iconName: 'warning',
        body: paragraphs(`${plural(plan.replace, 'file')} of ${plan.name} ${plan.replace === 1 ? 'has' : 'have'} the name of a file in ${texPath('replacements')} already.`,
          `Importing replaces ${plan.replace === 1 ? 'it' : 'them'}.${plan.files > plan.replace
            ? ` The other ${plural(plan.files - plan.replace, 'file')} ${plan.files - plan.replace === 1 ? 'is' : 'are'} added.` : ''}`),
        actions: [
          { label: 'Cancel', value: false, autofocus: true },
          { label: 'Replace', value: true, kind: 'filled' },
        ],
        dismissValue: false,
      });
      if (!replace) {
        call('texImportCancel').catch(() => {});
        return;
      }
    }
    texImportCancelled = false;
    texImportCount = null;
    setTexImportRunning(true);
    const poll = setInterval(() => {
      call('texImportProgress', {}, 0).then((p) => {
        if (!texImportRunning || !p?.busy) return;
        texImportCount = p;
        showTexImportProgress();
      }).catch(() => {});
    }, 400);
    let result;
    try {
      result = await call('texImportRun', {}, 0);
    } finally {
      clearInterval(poll);
      setTexImportRunning(false);
    }
    const replaced = result.replaced ? `, ${result.replaced.toLocaleString()} replaced` : '';
    const skipped = plan.skipped ? ` ${plural(plan.skipped, 'other file')} left out.` : '';
    texImportNote = `Imported ${plural(result.copied, 'file')} from ${plan.name}${replaced}.${skipped}`;
    const note = document.getElementById('texpack-note');
    if (note) note.textContent = texImportNote;
    snackbar(`Imported ${plural(result.copied, 'texture')}.`);
  } catch (error) {
    snackbar(error.message);
  } finally {
    setTexImporting(false);
    texPackAt = 0;
    loadTexPack();
  }
}
// An import that a crash interrupted and that recovery at launcher start could not finish (a damaged journal, a file that
// stays locked) keeps .import-tmp, and imports are refused until it is gone. texPackInfo says so (interrupted); the row
// names where the old textures are and offers the way out: texImportDiscard puts back what it can, keeps the rest in
// import-leftovers, then deletes .import-tmp.
let texDiscarding = false;
const texInterruptedShown = () => !!texPack?.interrupted && !texImportRunning;
function texInterrupted() {
  return h('div', { class: 'row__supporting texpack-interrupted', id: 'texpack-interrupted', role: 'alert', hidden: !texInterruptedShown() },
    h('span', {}, icon('warning', 'icon--sm'),
      `An earlier import was interrupted. Old textures are in ${texPath('.import-tmp')}${host.sep}old.`),
    h('button', { class: 'button button--text button--small', type: 'button', id: 'texpack-discard', disabled: texDiscarding,
      onclick: discardTexImport }, 'Discard the interrupted import'));
}
function showTexInterrupted() {
  const box = document.getElementById('texpack-interrupted');
  if (!box) return;
  box.hidden = !texInterruptedShown();
  document.getElementById('texpack-discard').disabled = texDiscarding;
}
async function discardTexImport() {
  if (texDiscarding || texImporting) return;
  const yes = await dialog({
    title: 'Discard the interrupted import?',
    iconName: 'warning',
    body: paragraphs(`Old textures go back to ${texPath('replacements')} where their place is free. Any that cannot are kept `
      + `in ${texPath('import-leftovers')}.`,
      `Then ${texPath('.import-tmp')} is deleted. Old textures the import was still holding are never deleted.`),
    actions: [
      { label: 'Cancel', value: false, autofocus: true },
      { label: 'Discard', value: true, kind: 'filled' },
    ],
    dismissValue: false,
  });
  if (!yes) return;
  texDiscarding = true;
  showTexInterrupted();
  try {
    const result = await call('texImportDiscard', {}, 0);
    texImportNote = result.message;
    const note = document.getElementById('texpack-note');
    if (note) note.textContent = texImportNote;
    snackbar('Discarded the interrupted import.');
  } catch (error) {
    snackbar(error.message);
  } finally {
    texDiscarding = false;
    texPackAt = 0;
    loadTexPack();
    showTexInterrupted();
  }
}
function texPackRows() {
  const importButton = (disabled) => h('button', {
    class: 'button button--filled', type: 'button', id: 'texpack-import', disabled: disabled || texImporting, onclick: importTexPack,
  }, icon('download'), texImporting ? 'Importing…' : 'Import Texture Pack');
  if (!texPackShown()) {
    const why = host.platform === 'macos' ? 'Not in the Mac launcher yet.' : 'PCSX2 GS and Native renderers only.';
    return row('Display.TexturePack', 'Texture pack', why, importButton(true), { disabled: true });
  }
  loadTexPack();
  const off = state.settings['Display.TexturePack'] === '0';
  const native = isNative();
  return [
    h('div', { class: 'row texpack' },
      h('div', {},
        h('div', { class: 'row__title' }, 'Texture pack'),
        h('div', { class: 'row__supporting' }, 'Replaces the game\'s textures with the ones from a pack you import (.zip or folder).'),
        h('div', { class: 'row__supporting', id: 'texpack-count', role: 'status' }, texPackCountText()),
        texImportProgress(),
        texInterrupted(),
        h('div', { class: 'row__supporting texpack-note', id: 'texpack-note', 'aria-live': 'polite' }, texImportNote),
        h('div', { class: 'row__supporting texpack-png', id: 'texpack-png' }, texPackPngText()),
        native ? h('div', { class: 'row__supporting' }, 'The Native renderer draws pack textures at most at the render scale.') : null),
      h('div', { class: 'row__control' }, importButton(false))),
    h('div', { class: 'ai-panel texpack-options', role: 'group', 'aria-label': 'Texture pack options' },
      row('Display.TexturePack', 'Use the texture pack', null,
        h('div', { class: 'texpack-use' },
          h('button', { class: 'button button--text button--small', type: 'button', onclick: () => { texPackAt = 0; open('textures'); } },
            icon('folder', 'icon--sm'), 'Open folder'),
          toggle('Display.TexturePack'))),
      native ? null : row('Display.TexturePrecache', 'Load all at start',
        'Reads the whole pack while the game starts, so no texture appears late. Starting takes longer and uses more memory.',
        toggle('Display.TexturePrecache', off), { disabled: off }),
      native ? null : row('Display.TextureDump', 'Dump textures (for pack makers)',
        `Saves each texture the game shows to ${texPath('dumps')}, to make a pack from. Leave it off to play.`,
        toggle('Display.TextureDump'))),
  ];
}

function buttonIconsRow() {
  const raw = state.settings['Input.ButtonIcons'];
  const current = BUTTON_ICONS.some(([value]) => value === raw) ? raw : 'playstation';
  const text = (value) => (value === 'playstation' ? BUTTON_ICON_HINTS[value] : `${BUTTON_ICON_HINTS[value]} Sticks and the D-pad keep their icons.`);
  return row('Input.ButtonIcons', 'Button icons', text(current),
    group('Input.ButtonIcons', BUTTON_ICONS, false, current), { variants: BUTTON_ICONS.map(([value]) => text(value)) });
}

// The page is rebuilt on every change. Keep it still (launcher-anchor-1202): the clicked option stays where it was (the
// pane's own scroll anchoring is off, app.css), and the page keeps its old height while that height is on screen, so a
// shorter page cannot pull the scroll back when the pane is scrolled to the bottom.
let anchor = null;
function noteAnchor(radio) { // from each option's click, before the change (mouse, keyboard or script)
  anchor = { group: radio.parentElement.getAttribute('aria-labelledby'), text: radio.textContent, top: radio.getBoundingClientRect().top };
}
function holdHeight(section) {
  if (section.offsetHeight) section.style.minHeight = `${section.offsetHeight}px`;
}
function releaseHeight() {
  const section = document.getElementById('page-settings'), pane = document.getElementById('pane');
  if (!section?.style.minHeight || !pane) return;
  const last = section.lastElementChild;
  const natural = last ? last.getBoundingClientRect().bottom - section.getBoundingClientRect().top + parseFloat(getComputedStyle(section).paddingBottom) : 0;
  // the part below the real content is off screen: dropping it changes nothing the player sees
  if (section.getBoundingClientRect().top + natural >= pane.getBoundingClientRect().bottom) section.style.minHeight = '';
}
document.getElementById('pane')?.addEventListener('scroll', releaseHeight, { passive: true });
function keepAnchor(section) {
  const target = anchor;
  anchor = null;
  if (!target) { releaseHeight(); return; }
  const pane = document.getElementById('pane');
  const find = () => [...section.querySelectorAll(`[aria-labelledby="${CSS.escape(target.group)}"] [role="radio"]`)].find((b) => b.textContent === target.text);
  const until = performance.now() + 400; // the AI panel folds in 300 ms
  const step = () => {
    const el = find();
    if (!el || !section.isConnected) return;
    const delta = el.getBoundingClientRect().top - target.top;
    if (Math.abs(delta) >= 0.5) pane.scrollTop += delta;
    if (performance.now() < until) requestAnimationFrame(step);
    else releaseHeight();
  };
  step();
}

export function renderSettings(section) {
  const oldPanel = section.querySelector('.ai-panel');
  holdHeight(section);
  const builtin = state.settings['Display.Renderer'] === 'builtin';
  const filtersOn = isPcsx2() || isNative();
  const vsync = state.settings['Display.Vsync'] ?? '2';
  const rawMode = state.settings['Display.Mode'];
  const mode = rawMode === 'exclusive' ? 'borderless' : MODES.some(([value]) => value === rawMode) ? rawMode : 'windowed';
  const ai = isNative() && state.settings['Display.NativeTexUpscale'] === 'esrgan';
  bakeRow = null;
  clear(section).append(
    h('header', { class: 'banner' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline banner__overline--status' }, h('span', { class: 'serial' }, 'toa.ini'),
          h('span', { class: 'banner__overline-text' }, 'Changes are saved as you make them and apply the next time you start the game.'),
          h('span', { class: 'chip chip--ok chip--slot', id: 'settings-saved', 'aria-hidden': 'true' }, icon('check'), 'Saved'),
          h('span', { class: 'visually-hidden', id: 'settings-saved-live', role: 'status' })),
        h('h1', { id: 'settings-title' }, 'Settings')),
      previewPanel()),
    // a row of tabs over the card; wide windows (app.css, >= 1200 px): a column beside it
    h('nav', { class: 'side-tabs', 'aria-label': 'Sections' }, SECTIONS.map(([id, label]) =>
      h('button', { class: 'side-tabs__item', type: 'button', 'data-section': id, 'aria-current': id === openSection ? 'true' : null, onclick: () => openTab(id) }, label))),
    card('screen', 'Screen', 'How the game fits your display.',
      row('Display.Mode', 'Display mode', MODE_HINTS[mode], group('Display.Mode', MODES, false, mode), { variants: Object.values(MODE_HINTS) }),
      row('Display.Widescreen', 'Widescreen', WIDESCREEN_HINT,
        group('Display.Widescreen', WIDESCREENS, false, widescreenOn() ? state.settings['Display.Widescreen'] : 'off')),
      widescreenOn()
        ? row('Display.Aspect', 'Aspect ratio', 'Set by Widescreen.', group('Display.Aspect', ASPECTS, true, null), { disabled: true })
        : row('Display.Aspect', 'Aspect ratio', 'The game draws 4:3. 16:9 and Fill window stretch it.',
          group('Display.Aspect', ASPECTS, builtin), { disabled: builtin }),
      frameRateRow(builtin),
      row('Game.Field60', '60 FPS in towns and dungeons',
        'Towns, dungeons and the world map run at 60 frames a second instead of 30. A place too heavy for your PC goes back to 30.',
        toggle('Game.Field60')),
      row('Display.FpsCounter', 'Frame rate counter', 'F3 shows or hides it in the game.', toggle('Display.FpsCounter')),
      isPcsx2() ? row('Display.Vsync', 'Vertical sync', VSYNC_HINTS[vsync], group('Display.Vsync', VSYNC), { variants: Object.values(VSYNC_HINTS) }) : null), // PCSX2 GS's own setting
    card('graphics', 'Graphics', 'Makes the game look sharper than it did on a PS2.',
      rendererRow(),
      rendererNote(),
      h('div', { class: 'list__subheader' }, 'Picture'),
      scaleRow(builtin),
      row('Display.NativePresentSharp', 'Sharp scaling', isNative()
        ? 'Keeps the picture crisp when it is fitted to your window.' : NATIVE_ONLY,
        toggle('Display.NativePresentSharp', !isNative()), { disabled: !isNative() }),
      isNative() ? null : row('Display.FXAA', 'Anti-aliasing (FXAA)', filtersOn ? 'Softens jagged, stair-step edges.' : FILTERS_ONLY,
        toggle('Display.FXAA', !filtersOn), { disabled: !filtersOn }),
      h('div', { class: 'list__subheader' }, 'Textures and text'),
      row('Display.NativeTexUpscale', 'Texture upscaling', !isNative() ? NATIVE_ONLY : TEX_UPSCALE_HINTS[state.settings['Display.NativeTexUpscale']] ?? TEX_UPSCALE_HINTS.off,
        group('Display.NativeTexUpscale', TEX_UPSCALE.filter(([v]) => host.esrgan || v !== 'esrgan'), !isNative()),
        { disabled: !isNative(), variants: Object.values(TEX_UPSCALE_HINTS) }), // all texts: an ini value the page does not offer (esrgan on macOS) shows its text too
      // the AI rows sit in one tonal panel under the choice they belong to (macOS: only Prepare while playing, as before)
      ai ? h('div', { class: 'ai-panel', role: 'group', 'aria-label': 'AI textures' },
        prebakeRow(),
        host.esrgan ? cacheSizeRow() : null,
        host.backgroundBake ? row('Display.PrebakeBackground', 'Prepare after closing',
          'Carries on after you close the launcher. It waits while you play or when your laptop runs on battery. The tray icon shows how far it is.',
          toggle('Display.PrebakeBackground')) : null,
        row('Display.PrebakeWhilePlaying', 'Prepare while playing',
          'While you play, the game prepares the textures it needs right now, using only spare graphics card time.',
          toggle('Display.PrebakeWhilePlaying'))) : null,
      row('Display.NativeTexFilter', 'Close-up textures', isNative()
        ? 'How textures look when the camera gets close. Sharp keeps more detail; Smooth is the softer PS2 look.' : NATIVE_ONLY,
        group('Display.NativeTexFilter', TEX_FILTERS, !isNative()), { disabled: !isNative() }),
      row(anisotropyKey(), 'Anisotropic filtering', filtersOn ? 'Keeps floors, roads and walls sharp into the distance.' : FILTERS_ONLY,
        group(anisotropyKey(), ANISOTROPY, !filtersOn), { disabled: !filtersOn }),
      row('Display.NativeHdText', 'Sharp text', isNative()
        ? 'Keeps letters and menu art clean instead of blurry when the resolution is raised.' : NATIVE_ONLY,
        toggle('Display.NativeHdText', !isNative()), { disabled: !isNative() }),
      texPackRows()),
    card('game', 'Game', '',
      row('Game.SkipIntro', 'Skip intro', 'Skips the company logos at start-up. Once you have a save, the opening movie is skipped too.',
        toggle('Game.SkipIntro')),
      buttonIconsRow(),
      extraArtesRow(),
      l2SwitchRow(),
      battleSubsRow(),
      row('Game.AutosaveIcon', 'Autosave icon', 'Shows the small icon in the corner while the game saves by itself. Off only hides the icon: the game still autosaves.',
        toggle('Game.AutosaveIcon'))),
    card('sound', 'Sound', 'Changes take effect the next time you start the game.',
      row('Audio.Mute', 'Mute', 'Turns all game sound off.', h('input', {
        class: 'switch', type: 'checkbox', role: 'switch', 'aria-labelledby': 'label-Audio.Mute', checked: state.settings['Audio.Mute'] === '1',
        onchange: (event) => { setSetting('Audio.Mute', event.target.checked ? '1' : '0'); rerender('settings'); }, // the sliders follow
      })),
      volumeRow('Audio.MusicVolume', 'Music', 'Background music, including the world map theme and short fanfares.'),
      volumeRow('Audio.EffectsVolume', 'Sound effects', 'Footsteps, attacks, menus and everything else the world makes.'),
      volumeRow('Audio.VoiceVolume', 'Voices', 'Spoken lines in scenes, skits and battles.'),
      volumeRow('Audio.MovieVolume', 'Movies', 'The sound of the animated cutscenes.')));
  playMotion(section, oldPanel);
  keepAnchor(section);
}
