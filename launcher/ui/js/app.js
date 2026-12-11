// The launcher's page: state from toa_launcher.exe, the rail's pages, and the Play and Tools pages. Settings,
// Controls and Saves have their own modules.
import { call, on, inLauncher } from './bridge.js';
import { h, icon, clear, snackbar, dialog, paragraphs, bytes, when, duration, host, setHost } from './ui.js';
import { renderSettings, settingsSummary, focusSetting } from './settings.js';
import { renderControls, showControls, hideControls } from './controls.js';
import { renderSaves, refreshSaves, savesData, wantedFormat, backupText } from './saves.js';
import { renderCheats, refreshCheats, cheatsOn, cheatsShown } from './cheats.js';
import { showNotes, notesAfterUpdate } from './notes.js';
import { updateCard, startUpdates } from './update.js';

export const state = {
  init: null,
  settings: {},
  pad: {},
  disc: null,
  states: [],
  running: false,
  startedAt: 0,
  lastRun: null,
  page: 'play',
  texImporting: false, // settings.js: a texture pack import runs (Play is off)
};

const PAGES = ['play', 'settings', 'controls', 'saves', 'cheats', 'tools'];
const LOG_LIMIT = 2000;
const media = matchMedia('(prefers-color-scheme: dark)');
let testMode = false;

// ---- Settings writes (shared with settings.js) ------------------------------------------------------------

const dirty = {};
let saveTimer = 0;
export function setSetting(key, value) {
  state.settings[key] = value;
  dirty[key] = value;
  clearTimeout(saveTimer);
  saveTimer = setTimeout(flushSettings, 250);
  if (key === 'Launcher.Theme') applyTheme();
}

async function flushSettings() {
  const values = { ...dirty };
  for (const key of Object.keys(values)) delete dirty[key];
  if (!Object.keys(values).length) return;
  try {
    await call('saveSettings', { values });
    document.dispatchEvent(new CustomEvent('settings-saved'));
  } catch (error) {
    snackbar(error.message);
  }
}

export function applyTheme() {
  const theme = state.settings['Launcher.Theme'] ?? 'system';
  const dark = theme === 'dark' || (theme === 'system' && media.matches);
  document.documentElement.dataset.theme = dark ? 'dark' : 'light';
}
media.addEventListener('change', applyTheme);

export function go(page) {
  if (location.hash !== `#${page}`) location.hash = page;
  else show(page);
}

// ---- Pages -------------------------------------------------------------------------------------------------

const renderers = {
  play: renderPlay,
  settings: renderSettings,
  controls: renderControls,
  saves: renderSaves,
  cheats: renderCheats,
  tools: renderTools,
};

export function rerender(page = state.page) {
  const section = document.getElementById(`page-${page}`);
  if (section && state.init) renderers[page](section);
}

function show(page) {
  if (!PAGES.includes(page) || (page === 'cheats' && !cheatsShown())) page = 'play';
  const previous = state.page;
  state.page = page;
  for (const item of document.querySelectorAll('.rail__item')) {
    if (item.dataset.page === page) item.setAttribute('aria-current', 'page');
    else item.removeAttribute('aria-current');
  }
  for (const section of document.querySelectorAll('.page')) {
    const visible = section.dataset.page === page;
    section.hidden = !visible;
    if (visible && previous !== page && !testMode) {
      section.classList.remove('is-entering');
      void section.offsetWidth;
      section.classList.add('is-entering');
    }
  }
  if (previous === 'controls' && page !== 'controls') hideControls();
  rerender(page);
  if (page === 'controls') showControls();
  if (page === 'saves') refreshSaves();
  if (page === 'cheats') refreshCheats();
  if (page === 'tools') {
    refreshCache();
    refreshSaves().then(() => { if (state.page === 'tools') rerender('tools'); });
  }
  document.getElementById('pane').scrollTop = 0;
}

window.addEventListener('hashchange', () => {
  const page = location.hash.slice(1);
  if (page !== state.page) show(page);
});

// ---- Play --------------------------------------------------------------------------------------------------

const logElement = h('div', { class: 'log', role: 'log', 'aria-label': 'toa.exe output', tabindex: '0' });
let logLines = 0;
let logCollapsed = false;

function appendLog(lines) {
  const stick = logElement.scrollHeight - logElement.scrollTop - logElement.clientHeight < 24;
  const fragment = document.createDocumentFragment();
  for (const line of lines) {
    const kind = /^(error|fatal)[:\s]|\[error\]|exception/i.test(line) ? 'log__line--error'
      : line.startsWith('[toa_launcher') ? 'log__line--note' : '';
    fragment.append(h('div', { class: kind }, line));
  }
  logElement.append(fragment);
  logLines += lines.length;
  while (logElement.childElementCount > LOG_LIMIT) logElement.firstElementChild.remove();
  if (stick) logElement.scrollTop = logElement.scrollHeight;
  const count = document.getElementById('log-count');
  if (count) count.textContent = `${logLines.toLocaleString()} lines`;
}

function discReady() {
  const disc = state.disc;
  return Boolean(disc?.ok && disc.discFolder && disc.gameExe);
}

// The game's files (disc\ next to the launcher) come from the chosen image: the launcher copies and checks them by
// itself (discExtract events). Play stays off until they are there.
function gameFilesNotice(disc) {
  const extract = disc.extract ?? {};
  if (extract.running) {
    const total = extract.total || 11;
    const bar = h('div', { class: 'progress progress--value', role: 'progressbar', 'aria-label': 'Copying the game\'s files',
      'aria-valuemin': 0, 'aria-valuemax': total, 'aria-valuenow': extract.done });
    bar.style.setProperty('--progress-value', `${Math.round((extract.done / total) * 100)}%`);
    return h('div', { class: 'notice notice--warning notice--extract' }, icon('disc'),
      h('div', {}, h('div', { class: 'notice__title' }, 'Copying the game\'s files from your disc image'),
        `File ${Math.min(extract.done + 1, total)} of ${total}${extract.name ? `: ${extract.name}` : ''}. Play is ready when it finishes.`,
        bar), null);
  }
  if (extract.error) {
    return h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, 'The game\'s files could not be copied'), extract.error),
      disc.ok ? h('button', { class: 'button button--text', type: 'button', onclick: retryExtract }, 'Try again') : null);
  }
  // First run (no disc image yet) is a plain step, not a warning: no red mark.
  return h('div', { class: disc.iso ? 'notice notice--warning' : 'notice' }, icon(disc.iso ? 'warning' : 'disc'),
    h('div', {}, h('div', { class: 'notice__title' }, 'The game\'s files are not here yet'),
      'They are copied from your disc image once it is chosen: choose your copy of the USA disc.'), null);
}

async function retryExtract() {
  try {
    state.disc = await call('disc', { retry: true });
    rerender('play');
  } catch (error) {
    snackbar(error.message);
  }
}

function fileName(path) {
  return path ? path.split(/[\\/]/).pop() : '';
}

function discCard() {
  const disc = state.disc ?? {};
  const ready = disc.ok;
  const checks = [];
  if (disc.exists && disc.serial) {
    checks.push(h('span', { class: `chip ${ready ? 'chip--ok' : 'chip--error'}` },
      icon(ready ? 'check-circle' : 'error'), disc.serial));
  }
  if (disc.exists) checks.push(h('span', { class: 'chip' }, bytes(disc.size)));
  const extract = disc.extract ?? {};
  checks.push(disc.discFolder
    ? h('span', { class: 'chip chip--ok', title: disc.discFolder }, icon('check-circle'), 'Game files')
    : extract.running
      ? h('span', { class: 'chip' }, icon('disc'), `Game files ${Math.min(extract.done + 1, extract.total)}/${extract.total}`)
      : disc.iso
        ? h('span', { class: 'chip chip--look' }, icon('warning'), 'Game files missing')
        : h('span', { class: 'chip' }, icon('disc'), 'No game files yet'));

  const notices = [];
  if (!disc.gameExe) {
    notices.push(h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, `${host.game} is missing`),
        'It belongs in the same folder as the launcher.'), null));
  }
  // No disc image chosen yet (first run) is not an error: the game files notice below asks for one.
  if (disc.iso && (disc.exists === false || disc.error)) {
    notices.push(h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, disc.exists === false ? 'Disc image not found' : 'This disc image cannot be used'),
        disc.error || 'Choose your copy of the USA disc.'), null));
  }
  // Linux: no Vulkan loader (the host checks for libvulkan.so.1); the game would start in its slow fallback renderer.
  if (disc.vulkanMissing) {
    notices.push(h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, 'Vulkan is missing'), disc.vulkanMissing), null));
  }
  if (!disc.discFolder) notices.push(gameFilesNotice(disc));
  if (disc.source === 'environment') {
    notices.push(h('div', { class: 'notice' }, icon('info'),
      h('div', {}, 'TOA_ISO is set in your environment, so it decides the disc image, not toa.ini.'), null));
  }

  const name = disc.iso ? fileName(disc.iso) : 'No disc image';
  return h('div', { class: 'card disc-card' },
    h('div', { class: 'disc-card__info' },
      h('div', { class: 'muted small' }, disc.source === 'default' ? 'Disc image (default place)' : 'Disc image'),
      h('div', { class: 'disc-card__name' }, name),
      disc.iso ? h('div', { class: 'path' }, disc.iso) : null,
      h('div', { class: 'disc-card__checks' }, checks),
      h('div', { class: 'disc-card__actions' },
        h('button', { class: 'button button--tonal', type: 'button', onclick: chooseIso, disabled: state.running },
          icon('disc'), disc.iso ? 'Change disc image…' : 'Choose disc image…'),
        h('span', { class: 'muted small' }, 'or drop the .iso on this window'))),
    notices);
}

async function chooseIso() {
  try {
    const result = await call('chooseIso', {}, 0);
    if (result.cancelled) return;
    handleIsoResult(result);
  } catch (error) {
    snackbar(error.message);
  }
}

function handleIsoResult(result) {
  state.disc = result.disc;
  if (result.accepted) snackbar(`Using ${fileName(result.path)}`);
  else snackbar(result.error || 'This file cannot be used.');
  rerender('play');
}

// The hero's one action: Play, or the running game's time and Stop. A blocked Play says what is missing.
// (Starting from a save state is on the Saves page; [Launcher] Resume / State in an older toa.ini are ignored.)
function primaryAction() {
  if (state.running) {
    return h('div', { class: 'hero__go' },
      h('button', { class: 'button button--filled button--hero', type: 'button', disabled: true },
        icon('play'), 'In game'),
      h('div', { class: 'hero__running' },
        h('span', { class: 'hero__elapsed', id: 'elapsed' }, elapsedText()),
        h('button', { class: 'button button--danger-text button--small', type: 'button', onclick: stopGame },
          icon('stop', 'icon--sm'), 'Stop game')));
  }
  const ready = discReady();
  return h('div', { class: 'hero__go' },
    h('button', {
      class: 'button button--filled button--hero', type: 'button', disabled: !ready || state.texImporting,
      onclick: () => play(false, ''),
    }, icon('play'), 'Play'),
    ready ? (state.texImporting ? h('div', { class: 'hero__hint' }, icon('download', 'icon--sm'), 'Importing a texture pack…') : null)
      : state.disc?.extract?.running
        ? h('div', { class: 'hero__hint' }, icon('disc', 'icon--sm'), 'Copying the game\'s files…')
        : state.disc?.iso || state.disc?.extract?.error
          ? (state.disc?.extract?.error
            ? h('div', { class: 'hero__hint hero__hint--blocked' }, icon('error', 'icon--sm'), 'The game\'s files could not be copied: see below')
            : h('div', { class: 'hero__hint hero__hint--look' }, icon('warning', 'icon--sm'), 'Choose the disc image below to play'))
          : h('div', { class: 'hero__hint' }, icon('disc', 'icon--sm'), 'Choose your disc image below to play'));
}

function elapsedText() {
  return state.startedAt ? `Running for ${duration((Date.now() - state.startedAt) / 1000)}` : 'Running';
}
setInterval(() => {
  const element = document.getElementById('elapsed');
  if (element) element.textContent = elapsedText();
}, 15000);

function runReport() {
  const run = state.lastRun;
  if (!run || !run.failed) return null;
  return h('div', { class: 'notice notice--error run-report' }, icon('error'),
    h('div', {},
      h('div', { class: 'notice__title' }, 'The game stopped'),
      h('div', {}, run.message),
      run.detail ? h('div', { class: 'mono small' }, run.detail) : null),
    h('button', { class: 'button button--text', type: 'button', onclick: () => open('log') }, 'Open log'));
}

function logCard() {
  const card = h('div', { class: `card log-card ${logCollapsed ? 'is-collapsed' : ''}` },
    h('div', { class: 'log-card__head' },
      h('span', { class: 'log-card__title' }, 'Log'),
      h('span', { class: 'log-card__count', id: 'log-count' }, logLines ? `${logLines.toLocaleString()} lines` : ''),
      h('button', { class: 'button button--text button--small', type: 'button', onclick: () => open('log') },
        icon('log', 'icon--sm'), 'Open log file'),
      h('button', {
        class: 'icon-button', type: 'button', 'aria-label': 'Show or hide the log', 'data-action': 'toggle-log',
        onclick: () => {
          logCollapsed = !logCollapsed;
          card.classList.toggle('is-collapsed', logCollapsed);
        },
      }, icon('expand'))),
    logElement);
  return card;
}

function renderPlay(section) {
  // launcher-art\banner.png (or .jpg, .webp) next to the program, else its first picture: the player's own.
  const art = state.init.art ?? [];
  const banner = art.find((name) => /^banner\.(png|jpe?g|webp)$/i.test(name)) ?? art[0];
  const backdrop = banner ? h('div', { class: 'art', 'aria-hidden': 'true' }) : null;
  if (backdrop) backdrop.style.backgroundImage = `url("${host.art}${encodeURIComponent(banner)}")`;
  clear(section).append(
    ...[
      backdrop,
      h('header', { class: `hero ${state.running ? 'is-running' : ''}` },
        h('div', { class: 'hero__text' },
          h('div', { class: 'hero__overline' },
            h('span', { class: 'serial' }, 'SLUS-21386'),
            h('span', {}, 'PlayStation 2 · NTSC-U · PC port')),
          h('h1', { id: 'play-title' }, 'Tales of the Abyss'),
          primaryAction(),
          h('div', { class: 'summary', 'aria-label': 'Current settings' },
            settingsSummary().map(([key, text]) => h('button', {
              class: 'chip', type: 'button', 'data-key': key, title: 'Change in Settings',
              onclick: () => { go('settings'); focusSetting(key); },
            }, text)),
            // Cheats on: a chip of its own, so nobody plays with them on without seeing it.
            cheatsShown() && cheatsOn() ? h('button', { class: 'chip chip--look', type: 'button', title: 'Change in Cheats', onclick: () => go('cheats') },
              icon('code'), `Cheats on (${cheatsOn()})`) : null)),
        h('div', { class: `disc ${discReady() ? '' : 'is-missing'} ${state.running ? 'is-spinning' : ''}`, 'aria-hidden': 'true' },
          h('div', { class: 'disc__label' }))),
      runReport(),
      discCard(),
      logCard(),
    ].filter(Boolean));
}

async function play(resume, stateName) {
  try {
    await flushSettings();
    await call('play', { resume, state: stateName });
  } catch (error) {
    snackbar(error.message);
  }
}

async function stopGame() {
  const choice = await dialog({
    title: 'Stop the game?',
    iconName: 'stop',
    // Windows ends toa at once (TerminateProcess); macOS and Linux send SIGTERM: toa closes as from its window (the
    // memory cards commit) and is killed only after 16 s.
    body: paragraphs(host.sep === '\\'
      ? `${host.game} is closed at once. Progress since your last save is lost.`
      : `${host.game} is asked to close, as with its window's close button; a save that is being written is finished `
        + 'first. If it has not closed after 16 seconds, it is closed at once. Progress since your last save is lost.',
      'Use this when the game does not respond.'),
    actions: [
      { label: 'Keep playing', value: false, autofocus: true },
      { label: 'Stop game', value: true, kind: 'danger' },
    ],
  });
  if (!choice) return;
  try {
    await call('stop');
  } catch (error) {
    snackbar(error.message);
  }
}

export async function open(what) {
  try {
    await call('open', { what });
  } catch (error) {
    snackbar(error.message);
  }
}

export async function shortcut(kind) {
  try {
    const result = await call('shortcut', { kind });
    snackbar(`Shortcut created: ${fileName(result.path)}`);
  } catch (error) {
    snackbar(error.message);
  }
}

// ---- Tools -------------------------------------------------------------------------------------------------

let cache = null;

async function refreshCache() {
  try {
    cache = await call('cacheInfo', {}, 0);
  } catch {
    cache = null;
  }
  if (state.page === 'tools') rerender('tools');
}

async function clearCache() {
  const choice = await dialog({
    title: 'Clear the shader cache?',
    iconName: 'sweep',
    body: paragraphs('PCSX2\'s renderer builds its shaders again the next time you play: the first minutes can stutter while it does.'),
    actions: [
      { label: 'Cancel', value: false, autofocus: true },
      { label: 'Clear', value: true, kind: 'filled' },
    ],
  });
  if (!choice) return;
  try {
    const result = await call('clearCache', {}, 0);
    snackbar(`Shader cache cleared (${bytes(result.freed)})`);
  } catch (error) {
    snackbar(error.message);
  }
  refreshCache();
}

// Each choice is a small picture of the launcher window in that theme, so the pick is visible before it is made.
function themeGroup() {
  const current = state.settings['Launcher.Theme'] ?? 'system';
  const mini = (theme) => h('span', { class: `mini mini--${theme}`, 'aria-hidden': 'true' },
    h('span', { class: 'mini__rail' }), h('span', { class: 'mini__bar' }), h('span', { class: 'mini__line' }));
  return h('div', { class: 'themes', role: 'radiogroup', 'aria-label': 'Appearance' },
    [['system', 'System'], ['light', 'Light'], ['dark', 'Dark']].map(([value, label]) =>
      h('button', {
        class: 'theme', type: 'button', role: 'radio', 'aria-checked': String(current === value),
        onclick: () => {
          setSetting('Launcher.Theme', value);
          rerender('tools');
        },
      }, value === 'system' ? h('span', { class: 'mini-pair' }, mini('light'), mini('dark')) : mini(value),
      h('span', { class: 'theme__label' }, icon('check', 'icon--sm'), label))));
}

function toolRow(title, supporting, controls, extra = null) {
  return h('div', { class: 'row' },
    h('div', {}, h('div', { class: 'row__title' }, title),
      supporting ? h('div', { class: 'row__supporting' }, supporting) : null, extra),
    h('div', { class: 'row__control' }, controls));
}

// The folder next to toa.exe, drawn as the tree it is: what each file or folder holds and the one action on it.
function treeRow(name, text, controls, extra = '') {
  return h('li', { class: `tree__row ${extra}` },
    h('span', { class: 'tree__name' }, name),
    h('span', { class: 'tree__text' }, text),
    h('span', { class: 'tree__control' }, controls));
}

function folderButton(what, label) {
  return h('button', { class: 'icon-button', type: 'button', 'aria-label': label, title: label, onclick: () => open(what) }, icon('folder'));
}

function renderTools(section) {
  const init = state.init;
  const cacheText = cache ? `${cache.files.toLocaleString()} files · ${bytes(cache.bytes)}` : 'Measuring…';
  clear(section).append(
    h('header', { class: 'banner banner--tools' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline' }, h('span', { class: 'serial' }, `Launcher ${init.version}`),
          init.webview ? `${host.webview}${init.webview}` : null),
        h('h1', { id: 'tools-title' }, 'Tools'),
        h('p', { class: 'banner__lead' }, 'Where this copy of the game keeps its files, and the few things worth doing to them.'),
        h('button', { class: 'button button--text button--small', type: 'button', onclick: () => showNotes({ current: init.version }) },
          icon('history', 'icon--sm'), `What's new in ${init.version}`))),
    h('div', { class: 'card tree' },
        h('div', { class: 'tree__root' },
          icon('folder'),
          h('div', { class: 'tree__path' }, init.exeDir),
          h('button', { class: 'button button--outlined button--small', type: 'button', onclick: () => open('game') }, 'Open')),
        h('ul', { class: 'tree__list' },
          treeRow('toa.ini', 'Every setting of the game and this launcher.',
            h('button', { class: 'button button--text button--small', type: 'button', onclick: () => open('ini') }, icon('open', 'icon--sm'), 'Open')),
          treeRow(`logs${host.sep}`, `last_run.log is everything ${host.game} printed; previous_run.log is the run before.`, [
            h('button', { class: 'button button--text button--small', type: 'button', onclick: () => open('log') }, icon('log', 'icon--sm'), 'Open log'),
            folderButton('logs', 'Open the logs folder')]),
          wantedFormat() === 'card' ? null
            : treeRow(`savedata${host.sep}`, 'Your save games, one file per save.', folderButton('savedata', 'Open the save folder')),
          wantedFormat() === 'card'
            ? treeRow(`memcards${host.sep}`, 'The memory cards the game saves to.', folderButton('memcards', 'Open the memory card folder')) : null,
          treeRow(`backups${host.sep}`, `Made on the Saves page. ${backupText(wantedFormat(), savesData())}`, folderButton('backups', 'Open the backups folder')))),
      h('div', { class: 'tools-layout' },
        h('div', { class: 'card list tools' },
          toolRow('Shader cache', 'Compiled shaders. Clear after a driver update or when the picture breaks.',
            h('button', { class: 'button button--outlined', type: 'button', onclick: clearCache, disabled: state.running || !cache?.files },
              icon('sweep'), 'Clear'),
            h('div', { class: 'tools__figure' }, cacheText)),
          toolRow('Desktop shortcuts', 'Play starts the game straight away, without this window.', [
            h('button', { class: 'button button--tonal', type: 'button', onclick: () => shortcut('play') }, icon('play'), 'Play'),
            h('button', { class: 'button button--outlined', type: 'button', onclick: () => shortcut('launcher') }, icon('desktop'), 'Launcher'),
          ])),
        h('div', { class: 'card appearance' },
          h('div', {}, h('div', { class: 'row__title' }, 'Appearance'),
            h('div', { class: 'row__supporting' }, 'The launcher\'s colours; the game is not affected.')),
          themeGroup()),
        updateCard()),
    h('div', { class: 'about' },
      h('p', {}, 'Runs your own copy of the USA disc. No game data is included. ',
        h('button', { class: 'button button--text button--small', type: 'button', onclick: () => open('licenses') }, 'Licenses'))));
}

// ---- Events from the launcher ------------------------------------------------------------------------------

on('log', ({ lines, dropped }) => {
  if (dropped) appendLog([`[toa_launcher] ${dropped} lines skipped here (they are in the log file)`]);
  appendLog(lines ?? []);
});

on('discExtract', async (progress) => {
  if (!state.disc) return;
  state.disc.extract = { ...(state.disc.extract ?? {}), ...progress };
  if (!progress.running) {
    try {
      state.disc = await call('disc');
    } catch {
      // keep what the page has
    }
    if (progress.ok) snackbar('The game\'s files are ready');
  }
  if (state.page === 'play') rerender('play');
});

on('gameStarted', () => {
  state.running = true;
  state.startedAt = Date.now();
  state.lastRun = null;
  logLines = 0;
  clear(logElement);
  document.getElementById('rail-status').hidden = false;
  rerender();
});

on('gameExited', (run) => {
  state.running = false;
  state.lastRun = run;
  document.getElementById('rail-status').hidden = true;
  if (run.failed) go('play');
  else snackbar(run.message || `The game closed after ${duration(run.seconds)}.`);
  refreshStates();
  rerender();
});

on('closeRequested', async ({ running, busy, installing }) => {
  if (installing) {
    // The launcher closes unless the update is already replacing files; then it stays open until that has finished.
    const close = await dialog({
      title: 'An update is being installed',
      body: paragraphs('Closing now stops it; your files stay as they were and the update can be installed again later.'),
      actions: [
        { label: 'Keep open', value: false, autofocus: true },
        { label: 'Stop and close', value: true, kind: 'danger' },
      ],
    });
    call(close ? 'quit' : 'keepOpen').catch(() => {});
    return;
  }
  if (busy) {
    await dialog({
      title: 'A file operation is running',
      body: paragraphs('Wait until the backup or restore has finished; closing now would stop it half-way.'),
      actions: [{ label: 'OK', value: true, kind: 'filled', autofocus: true }],
    });
    call('keepOpen').catch(() => {});
    return;
  }
  if (!running) return;
  const close = await dialog({
    title: 'Close the launcher?',
    body: paragraphs(`The game keeps running, but its log stops being written to logs${host.sep}last_run.log.`),
    actions: [
      { label: 'Keep open', value: false, autofocus: true },
      { label: 'Close launcher', value: true, kind: 'filled' },
    ],
  });
  call(close ? 'quit' : 'keepOpen').catch(() => {});
});

on('isoDropped', (result) => handleIsoResult(result));
on('notice', ({ text }) => snackbar(text));

async function refreshStates() {
  try {
    state.disc = await call('disc');
    const init = await call('init');
    state.states = init.states;
  } catch {
    // keep what the page has
  }
}

// A file dragged over the window: say what dropping does (the launcher takes the drop as a navigation).
let dragDepth = 0;
const dropHint = document.getElementById('drop-hint');
window.addEventListener('dragenter', (event) => {
  if (![...(event.dataTransfer?.types ?? [])].includes('Files')) return;
  dragDepth += 1;
  dropHint.hidden = false;
});
window.addEventListener('dragleave', () => {
  dragDepth = Math.max(0, dragDepth - 1);
  if (!dragDepth) dropHint.hidden = true;
});
window.addEventListener('drop', () => {
  dragDepth = 0;
  dropHint.hidden = true;
});

// ---- Start -------------------------------------------------------------------------------------------------

async function start() {
  if (!inLauncher) {
    document.body.textContent = 'This page is the launcher\'s window: open toa_launcher.exe.';
    return;
  }
  const init = await call('init');
  setHost(init.platform);
  if (!cheatsShown()) document.querySelector('.rail__item[data-page="cheats"]')?.remove();
  logElement.setAttribute('aria-label', `${host.game} output`);
  logElement.dataset.empty = `${host.game} writes here while it runs. The whole log is kept in logs${host.sep}last_run.log.`;
  state.init = init;
  state.settings = { ...init.settings };
  if (cheatsShown()) refreshCheats(); // the Play chip counts the cheats that will really be on
  state.pad = { ...init.pad };
  state.disc = init.disc;
  state.states = init.states;
  state.running = init.running;
  state.lastRun = init.lastRun;
  testMode = Boolean(init.test);
  if (init.test?.theme) state.settings['Launcher.Theme'] = init.test.theme;
  // HD audio is the only mode since the Audio quality row went: the pair that row wrote for "Original" goes back to
  // HD once. Other hand-written values (hermite, linear, ...) are the user's and stay.
  if (state.settings['Audio.Interp'] === 'gauss' && state.settings['Audio.AdxResample'] === 'off') {
    setSetting('Audio.Interp', 'sinc16');
    setSetting('Audio.AdxResample', 'sinc');
  }
  applyTheme();
  document.getElementById('rail-status').hidden = !state.running;
  if (init.lastRun?.tail?.length) appendLog(init.lastRun.tail);
  if (init.rejected?.length) {
    snackbar(`toa.ini had ${init.rejected.length} value(s) the launcher does not accept; the defaults are shown instead.`);
  }
  if (init.iniError) snackbar(`toa.ini could not be read: ${init.iniError}`);
  const page = init.test?.page || location.hash.slice(1) || 'play';
  if (location.hash.slice(1) !== page) location.hash = page;
  show(page);
  if (!testMode) notesAfterUpdate(init.version);
  startUpdates(init, testMode);
  if (testMode) {
    await new Promise((resolve) => setTimeout(resolve, 400));
    call('ready').catch(() => {});
  }
}

start().catch((error) => {
  console.error(error);
  document.body.textContent = `The launcher could not start: ${error.message}`;
});
