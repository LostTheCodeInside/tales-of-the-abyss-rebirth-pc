// The launcher's page: state from toa_launcher.exe, the rail's pages, and the Play and Tools pages. Settings,
// Controls and Saves have their own modules.
import { call, on, inLauncher } from './bridge.js';
import { h, icon, clear, snackbar, dialog, paragraphs, bytes, when, duration, host, setHost } from './ui.js';
import { renderSettings, settingsSummary, focusSetting } from './settings.js';
import { renderControls, showControls, hideControls, controlsVersion, reloadControls } from './controls.js';
import { renderSaves, refreshSaves, savesData, wantedFormat, backupText } from './saves.js';
import { renderAchievements, refreshAchievements } from './achievements.js';
import { renderCheats, refreshCheats, cheatsOn, cheatsShown } from './cheats.js';
import { showNotes, notesAfterUpdate } from './notes.js';
import { updateCard, startUpdates } from './update.js';
import { THEMES, setLook, look, helpLine, roundScore } from './look.js';
import { startPad, padHelp } from './pad.js';

export const state = {
  init: null,
  settings: {},
  pad: {},
  disc: null,
  states: [],
  running: false,
  startedAt: 0,
  stopping: null, // after Stop until the launcher reports the end: { since, overdue }
  lastRun: null,
  page: 'play',
  texImporting: false, // settings.js: a texture pack import runs (Play is off)
};

const PAGES = ['play', 'settings', 'controls', 'saves', 'cheats', 'tools', 'achievements'];
const LOG_LIMIT = 2000;
const media = matchMedia('(prefers-color-scheme: dark)');
let testMode = false;

// ---- Settings writes (shared with settings.js) ------------------------------------------------------------

const dirty = {};
let saveTimer = 0;
let settingChanges = 0;
export function setSetting(key, value) {
  settingChanges += 1;
  state.settings[key] = value;
  dirty[key] = value;
  clearTimeout(saveTimer);
  saveTimer = setTimeout(flushSettings, 250);
  call('holdSettings', { values: { ...dirty } }).catch(() => {}); // kept if the page stops before that (Windows)
  if (key === 'Launcher.Theme') applyTheme();
}

// toa.ini again: the game's own settings panel (F1) writes it too. A change made here meanwhile keeps its value; a
// launcher without the command keeps what it has. True when something was different.
export async function readIni(timeout = 5000) {
  const controls = controlsVersion();
  const changes = settingChanges;
  let fresh = null;
  try {
    fresh = await call('settings', {}, timeout);
  } catch {
    return false;
  }
  if (!fresh?.settings) return false;
  let changed = false;
  if (changes === settingChanges) {
    const settings = { ...fresh.settings, ...dirty };
    changed = Object.keys(settings).some((key) => settings[key] !== state.settings[key]);
    state.settings = settings;
  }
  return Boolean(fresh.pad && reloadControls(fresh.pad, controls)) || changed;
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
  setLook(state.settings['Launcher.Theme'] ?? 'system', media.matches);
  showHelp();
  tellPage();
}
media.addEventListener('change', applyTheme);

export function go(page) {
  if (location.hash !== `#${page}`) location.hash = page;
  else show(page);
}

// Yulia's Score colours every page on its own, the title bar with it (theme.h).
function tellPage() {
  document.documentElement.dataset.page = state.page;
  if (look() === 'score') call('page', { page: state.page }).catch(() => {});
}

const HELP = {
  settings: 'Picture, sound and game options',
  controls: 'Choose a binding, then press the new key',
  saves: 'Your saves and their backups',
  achievements: 'See what you have earned and what comes next',
  cheats: 'Switch cheats on or off',
  tools: 'Folders, updates and the launcher\'s colours',
};
function showHelp() {
  helpLine(HELP[state.page] ?? (state.running ? 'The game is running' : discReady() ? 'Start the game or choose another disc' : 'What the game still needs is shown below'), padHelp());
}

// ---- Pages -------------------------------------------------------------------------------------------------

const renderers = {
  play: renderPlay,
  settings: renderSettings,
  controls: renderControls,
  saves: renderSaves,
  achievements: renderAchievements,
  cheats: renderCheats,
  tools: renderTools,
};

// Pages that depend on the chosen disc's release follow it in the rail (Cheats: both releases since cheats-jp).
function syncRail() {
  const item = document.querySelector('.rail__item[data-page="cheats"]');
  if (item) item.hidden = !cheatsShown();
}

export function rerender(page = state.page) {
  syncRail();
  if (page === 'cheats' && !cheatsShown()) { show('play'); return; }
  const section = document.getElementById(`page-${page}`);
  if (section && state.init) renderers[page](section);
  showHelp();
}

function show(page) {
  if (!PAGES.includes(page) || (page === 'cheats' && !cheatsShown())) page = 'play';
  const previous = state.page;
  state.page = page;
  tellPage();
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
  if (page === 'achievements') refreshAchievements();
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

// The processor check (src/cpu_check.h, the same one toa runs at its start): false only when this computer's processor
// lacks an instruction set the game needs. Play stays off and the page says why.
function cpuBlocked() {
  return state.init?.cpu?.ok === false;
}

function cpuNotice() {
  if (!cpuBlocked()) return null;
  return h('div', { class: 'notice notice--error cpu-notice', role: 'alert' }, icon('error'),
    h('div', {},
      h('div', { class: 'notice__title' }, 'Processor not supported'),
      h('div', {}, state.init.cpu.message)));
}

// The chosen release's memory card folder next to the game (memcards, or memcards-jp for the Japanese disc).
export function cardFolder() {
  return state.disc?.release?.cardFolder ?? 'memcards';
}

// The game program of the chosen disc's release (toa.exe, or toa_jp.exe for the Japanese disc).
export function gameName() {
  return state.disc?.release?.game ?? host.game;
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
      'They are copied from your disc image once it is chosen: choose your copy of the USA or Japanese disc.'), null);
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
  // The release chip: which game this image is, so a player with both discs sees which one Play starts.
  if (disc.exists && disc.serial) {
    const release = ready ? disc.release : null;
    checks.push(h('span', { class: `chip ${ready ? 'chip--ok' : 'chip--error'}`, title: release ? `Starts ${release.game}` : null },
      icon(ready ? 'check-circle' : 'error'), release ? `${release.label} · ${disc.serial}` : disc.serial));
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
    // The Japanese disc runs on its own program, which a USA-only download does not have.
    const jp = disc.release?.id === 'jp';
    notices.push(h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, `${gameName()} is missing`),
        jp ? `The Japanese disc runs on its own program, ${gameName()}. Put it in the same folder as the launcher, or choose your USA disc.`
          : 'It belongs in the same folder as the launcher.'), null));
  }
  // No disc image chosen yet (first run) is not an error: the game files notice below asks for one.
  if (disc.iso && (disc.exists === false || disc.error)) {
    notices.push(h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, disc.exists === false ? 'Disc image not found' : 'This disc image cannot be used'),
        disc.error || 'Choose your copy of the USA or Japanese disc.'), null));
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
  if (state.running && state.stopping) {
    // Stop was asked: the game is ending. The page asks the launcher every second (watchGame), so it comes back to
    // Play even if the end event got lost; past a minute it says so and offers Stop again.
    const late = state.stopping.overdue;
    return h('div', { class: 'hero__go' },
      h('button', { class: 'button button--filled button--hero', type: 'button', disabled: true },
        icon('stop'), late ? 'Still closing' : 'Closing the game…'),
      late
        ? h('div', { class: 'hero__running' },
          h('span', { class: 'hero__hint hero__hint--look' }, icon('warning', 'icon--sm'),
            `${gameName()} has not ended after a minute.`),
          h('div', { class: 'hero__actions' },
            h('button', { class: 'button button--danger-text button--small', type: 'button', onclick: stopAgain },
              icon('stop', 'icon--sm'), 'Stop again'),
            h('button', { class: 'button button--text button--small', type: 'button', onclick: () => open('log') },
              'Open log')))
        : h('div', { class: 'hero__running' },
          h('span', { class: 'hero__hint' }, `Waiting for ${gameName()} to end`)));
  }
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
  if (cpuBlocked()) {
    return h('div', { class: 'hero__go' },
      h('button', { class: 'button button--filled button--hero', type: 'button', disabled: true }, icon('play'), 'Play'),
      h('div', { class: 'hero__hint hero__hint--blocked' }, icon('error', 'icon--sm'), 'The processor lacks what the game needs: see below'));
  }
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
  // The processor notice above says it already: toa's check (exit 76), an illegal instruction (Windows 0xC000001D, Linux
  // SIGILL = 128 + 4).
  if (cpuBlocked() && [76, 0xC000001D, 132].includes(run.code)) return null;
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
      h('header', { class: `hero ${state.running ? 'is-running' : ''} ${state.stopping ? 'is-closing' : ''}` },
        h('div', { class: 'hero__text' },
          h('div', { class: 'hero__overline' },
            h('span', { class: 'serial' }, state.disc?.release?.serial ?? 'SLUS-21386'),
            h('span', {}, `PlayStation 2 · ${state.disc?.release?.id === 'jp' ? 'NTSC-J' : 'NTSC-U'} · PC port`)),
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
          h('div', { class: 'disc__label' }), look() === 'score' ? roundScore(discReady() ? state.disc.serial : '') : null)),
      cpuNotice(),
      runReport(),
      discCard(),
      logCard(),
    ].filter(Boolean));
}

async function play(resume, stateName) {
  if (cpuBlocked()) {
    snackbar(state.init.cpu.message);
    return;
  }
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
      ? `${gameName()} is closed at once. Progress since your last save is lost.`
      : `${gameName()} is asked to close, as with its window's close button; a save that is being written is finished `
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
    return;
  }
  if (!state.running) return; // ended meanwhile
  state.stopping ??= { since: Date.now(), overdue: false };
  rerender();
  watchGame();
}

async function stopAgain() {
  try {
    await call('stop');
  } catch (error) {
    snackbar(error.message);
    return;
  }
  if (!state.running) return;
  state.stopping = { since: Date.now(), overdue: false };
  rerender();
  watchGame();
}

// The launcher's word on the game ('game': running, lastRun), not only its events: an event sent while the page
// reloads or sleeps is lost. Every 2 s while the game runs, every second after Stop (2 s past the minute), and when
// the window comes back into view.
let watchTimer = 0;
function watchGame() {
  clearTimeout(watchTimer);
  watchTimer = 0;
  if (!state.running) return;
  const wait = state.stopping && !state.stopping.overdue ? 1000 : 2000;
  watchTimer = setTimeout(async () => {
    watchTimer = 0;
    await syncGame();
    if (state.running && state.stopping && !state.stopping.overdue && Date.now() - state.stopping.since >= 60000) {
      state.stopping.overdue = true;
      rerender();
    }
    if (!watchTimer) watchGame();
  }, wait);
}

async function syncGame() {
  if (!state.running) return;
  try {
    const game = await call('game', {}, 5000);
    if (!game.running && state.running) gameEnded(game.lastRun || { message: `${gameName()} has ended.` });
  } catch {
    // no answer this time: the next round asks again
  }
}

document.addEventListener('visibilitychange', () => { if (!document.hidden) syncGame(); });
window.addEventListener('focus', () => {
  syncGame();
  if (state.page === 'achievements') refreshAchievements(); // earned in a game that is still open
  if (state.running) readIni().then((changed) => { if (changed) rerender(); }); // changed in the game's F1 panel meanwhile
});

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
    THEMES.map(([value, label]) =>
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
          treeRow(`logs${host.sep}`, `last_run.log is everything ${gameName()} printed; previous_run.log is the run before.`, [
            h('button', { class: 'button button--text button--small', type: 'button', onclick: () => open('log') }, icon('log', 'icon--sm'), 'Open log'),
            folderButton('logs', 'Open the logs folder')]),
          wantedFormat() === 'card' ? null
            : treeRow(`savedata${host.sep}`, 'Your save games, one file per save.', folderButton('savedata', 'Open the save folder')),
          wantedFormat() === 'card'
            ? treeRow(`${cardFolder()}${host.sep}`, 'The memory cards the game saves to.', folderButton('memcards', 'Open the memory card folder')) : null,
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
      h('p', {}, 'Runs your own copy of the USA or Japanese disc. No game data is included. ',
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
  state.stopping = null;
  state.startedAt = Date.now();
  state.lastRun = null;
  logLines = 0;
  clear(logElement);
  document.getElementById('rail-status').hidden = false;
  rerender();
  watchGame();
});

// The game ended: from the launcher's gameExited event, or from watchGame when that event got lost. Once per run.
function gameEnded(run) {
  if (!state.running) return;
  state.running = false;
  state.stopping = null;
  clearTimeout(watchTimer);
  watchTimer = 0;
  state.lastRun = run;
  document.getElementById('rail-status').hidden = true;
  if (run.failed) go('play');
  else snackbar(run.message || `The game closed after ${duration(run.seconds)}.`);
  refreshStates();
  if (state.page === 'achievements') refreshAchievements();
  rerender();
  readIni().then((changed) => { if (changed) rerender(); }); // what the F1 panel wrote
}

on('gameExited', (run) => gameEnded(run));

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
  state.init = init;
  state.settings = { ...init.settings };
  state.pad = { ...init.pad };
  state.disc = init.disc;
  syncRail();
  if (cheatsShown()) refreshCheats(); // the Play chip counts the cheats that will really be on
  logElement.setAttribute('aria-label', `${gameName()} output`);
  logElement.dataset.empty = `${gameName()} writes here while it runs. The whole log is kept in logs${host.sep}last_run.log.`;
  state.states = init.states;
  state.running = init.running;
  state.lastRun = init.lastRun;
  if (state.running) watchGame(); // a page loaded (or reloaded) while the game runs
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
  document.addEventListener('input-used', showHelp);
  startPad();
  if (testMode) {
    await new Promise((resolve) => setTimeout(resolve, 400));
    call('ready').catch(() => {});
  }
}

start().catch((error) => {
  console.error(error);
  document.body.textContent = `The launcher could not start: ${error.message}`;
});
