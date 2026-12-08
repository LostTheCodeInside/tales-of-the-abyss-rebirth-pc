// Updates from the game's releases on GitHub (launcher/update.h): the Updates card on the Tools page, the pop-up
// when a newer version is out, the install's progress and the restart into the new launcher.
import { call, on } from './bridge.js';
import { h, icon, clear, snackbar, dialog, paragraphs, bytes } from './ui.js';
import { state, setSetting } from './app.js';
import { parseChangelog, renderEntry } from './notes.js';

// checked: the last answer ({tag, version, newer, notes}); phase: idle | checking | installing | ready | failed.
const update = { phase: 'idle', checked: null, error: '', progress: null, failure: '' };
let progressDialog = null;

const phaseText = {
  download: 'Downloading',
  check: 'Checking the files',
  replace: 'Replacing the program files',
};

function notesBody(answer) {
  const entries = answer.notes ? parseChangelog(`## ${answer.version}\n${answer.notes}`) : [];
  return entries.length ? h('div', { class: 'notes notes--update' }, entries.map(renderEntry)) : null;
}

function progressBar(progress) {
  const known = progress && progress.phase === 'download' && progress.total > 0;
  const bar = h('div', { class: known ? 'progress progress--value' : 'progress', role: 'progressbar', 'aria-label': 'Update progress',
    ...(known ? { 'aria-valuemin': 0, 'aria-valuemax': progress.total, 'aria-valuenow': progress.done } : {}) });
  if (known) bar.style.setProperty('--progress-value', `${Math.round((progress.done / progress.total) * 100)}%`);
  return bar;
}

function progressLine(progress) {
  if (!progress) return 'Starting…';
  const text = phaseText[progress.phase] ?? 'Working';
  if (progress.phase === 'download' && progress.total > 0) return `${text}: ${bytes(progress.done)} of ${bytes(progress.total)}`;
  return `${text}…`;
}

// ---- Checking ------------------------------------------------------------------------------------------------

// quiet: the check when the launcher opens - no snackbar when there is nothing new or GitHub can't be reached, and
// no pop-up for the version the player chose to skip.
export async function checkForUpdate({ quiet = false } = {}) {
  if (byQuiver() || update.phase === 'checking' || update.phase === 'installing') return;
  update.phase = 'checking';
  update.error = '';
  repaint();
  try {
    update.checked = await call('updateCheck', {}, 60000);
  } catch (error) {
    update.phase = 'idle';
    update.error = error.message;
    repaint();
    if (!quiet) snackbar(error.message);
    return;
  }
  update.phase = 'idle';
  repaint();
  const answer = update.checked;
  if (!answer.newer) {
    if (!quiet) snackbar(`Version ${answer.current} is the latest.`);
    return;
  }
  if (quiet && answer.tag === state.settings['Launcher.SkipUpdate']) return;
  offerUpdate(answer);
}

async function offerUpdate(answer) {
  const choice = await dialog({
    title: `Version ${answer.version} is available`,
    iconName: 'download',
    body: [
      notesBody(answer),
      ...paragraphs(state.running
        ? 'Close the game first: the update replaces its program files.'
        : 'Your settings, saves, memory cards, save states and the game\'s disc files stay as they are.'),
    ],
    actions: [
      { label: 'Skip this version', value: 'skip' },
      { label: 'Later', value: 'later' },
      { label: 'Update now', value: 'update', kind: 'filled', autofocus: !state.running },
    ],
    dismissValue: 'later',
  });
  if (choice === 'skip') {
    setSetting('Launcher.SkipUpdate', answer.tag);
    snackbar(`Version ${answer.version} skipped. Tools > Updates can still install it.`);
  } else if (choice === 'update') {
    install(answer);
  }
}

// ---- Installing ----------------------------------------------------------------------------------------------

async function install(answer) {
  if (byQuiver()) return;
  if (state.running) {
    snackbar('Close the game first. Your files are unchanged.');
    return;
  }
  update.phase = 'installing';
  update.progress = null;
  update.failure = '';
  repaint();
  const body = h('div', { class: 'update-progress' });
  const paintDialog = () => clear(body).append(h('p', { class: 'update-progress__line' }, progressLine(update.progress)),
    progressBar(update.progress), h('p', { class: 'update-progress__note' }, 'Keep the launcher open until it has finished.'));
  paintDialog();
  progressDialog = paintDialog;
  const shown = dialog({
    title: `Updating to version ${answer.version}`,
    iconName: 'download',
    body,
    actions: [],
    onOpen: (element, finish) => {
      element.oncancel = (event) => event.preventDefault(); // no Escape while files are replaced
      progressDialog.finish = finish;
    },
  });
  let failure = '';
  try {
    await call('updateInstall', { tag: answer.tag }, 0);
  } catch (error) {
    failure = error.message;
  }
  progressDialog.finish?.();
  progressDialog = null;
  await shown;
  if (failure) {
    update.phase = 'failed';
    update.failure = failure;
    repaint();
    await dialog({
      title: 'The update was not installed',
      iconName: 'error',
      body: paragraphs(failure),
      actions: [
        { label: 'Release page', value: 'page' },
        { label: 'Close', value: 'close', kind: 'filled', autofocus: true },
      ],
      dismissValue: 'close',
    }).then((choice) => { if (choice === 'page') call('open', { what: 'releases' }).catch(() => {}); });
    return;
  }
  update.phase = 'ready';
  repaint();
  askRestart(answer);
}

async function askRestart(answer) {
  const restart = await dialog({
    title: `Version ${answer.version} is installed`,
    iconName: 'check-circle',
    body: paragraphs('Restart the launcher to use it. Until then this window stays on the old version.'),
    actions: [
      { label: 'Later', value: false },
      { label: 'Restart now', value: true, kind: 'filled', autofocus: true },
    ],
    dismissValue: false,
  });
  if (restart) restartLauncher();
}

function restartLauncher() {
  call('updateRestart').catch((error) => snackbar(error.message));
}

on('updateProgress', (progress) => {
  update.progress = progress;
  progressDialog?.();
  repaint();
});

// ---- The Tools page's card -----------------------------------------------------------------------------------

// A copy the Quiver launcher installed (it writes .quiver-version beside the program): Quiver replaces the files on an
// update, so this launcher neither checks nor installs (two updaters would fight over the same files).
function byQuiver() {
  return state.init.updatesBy === 'quiver';
}

function releasePageButton() {
  return h('button', { class: 'button button--outlined', type: 'button', onclick: () => call('open', { what: 'releases' }).catch(() => {}) },
    icon('open'), 'Release page');
}

function cardStatus() {
  const answer = update.checked;
  const current = state.init.version;
  if (byQuiver()) {
    return { title: `Version ${current}`, text: 'Updates are managed by Quiver. New versions are on the release page.',
      action: releasePageButton() };
  }
  if (state.init.updatesReady === false) {
    return { title: `Version ${current}`, text: 'Updates aren\'t set up in this build. New versions are on the release page.',
      action: releasePageButton() };
  }
  switch (update.phase) {
    case 'checking':
      return { title: 'Checking for updates…', text: 'Asking GitHub for the latest release.', bar: progressBar(null) };
    case 'installing':
      return { title: `Updating to version ${answer?.version ?? ''}`, text: progressLine(update.progress), bar: progressBar(update.progress) };
    case 'ready':
      return { title: `Version ${answer.version} is installed`, text: 'Restart the launcher to use it.',
        action: h('button', { class: 'button button--filled', type: 'button', onclick: restartLauncher }, icon('reset'), 'Restart') };
    case 'failed':
      return { title: 'The update was not installed', text: update.failure, error: true,
        action: answer?.newer ? h('button', { class: 'button button--outlined', type: 'button', onclick: () => install(answer) }, 'Try again') : null };
    default:
      break;
  }
  if (update.error) {
    return { title: 'Couldn\'t check for updates', text: update.error, error: true,
      action: h('button', { class: 'button button--outlined', type: 'button', onclick: () => checkForUpdate() }, 'Try again') };
  }
  if (answer?.newer) {
    const skipped = answer.tag === state.settings['Launcher.SkipUpdate'];
    return { title: `Version ${answer.version} is available`, text: skipped ? 'You chose to skip this version.' : `You have ${current}.`,
      action: h('button', { class: 'button button--filled', type: 'button', disabled: state.running,
        title: state.running ? 'Close the game first' : null, onclick: () => offerUpdate(answer) }, icon('download'), 'Update') };
  }
  return { title: `Version ${current}`, text: answer ? 'This is the latest version.' : 'Not checked yet.',
    action: h('button', { class: 'button button--outlined', type: 'button', onclick: () => checkForUpdate() }, 'Check now') };
}

// updatesReady: true = the updater is there; false = a build without the release key; absent = a host without the
// updater (Linux, macOS): no card at all, unless Quiver keeps the copy up to date (updatesBy, any host): then the card
// says so, without the switch.
export function updateCard() {
  if (state.init.updatesReady === undefined && !byQuiver()) return null;
  const status = cardStatus();
  const key = 'Launcher.CheckUpdates';
  return h('div', { class: 'card list update-card', id: 'update-card' },
    h('div', { class: `row update-card__status${status.error ? ' update-card__status--error' : ''}`, 'aria-live': 'polite' },
      h('div', {},
        h('div', { class: 'row__title' }, status.title),
        h('div', { class: 'row__supporting' }, status.text),
        status.bar ?? null),
      h('div', { class: 'row__control' }, status.action ?? null)),
    byQuiver() ? null : h('div', { class: 'row' },
      h('div', {},
        h('div', { class: 'row__title', id: `label-${key}` }, 'Check for updates when the launcher opens'),
        h('div', { class: 'row__supporting' }, 'Asks GitHub for a newer release. Nothing is installed without your OK.')),
      h('div', { class: 'row__control' },
        h('input', {
          class: 'switch', type: 'checkbox', role: 'switch', 'aria-labelledby': `label-${key}`,
          checked: state.settings[key] !== '0' && state.init.updatesReady !== false,
          disabled: state.init.updatesReady === false,
          onchange: (event) => setSetting(key, event.target.checked ? '1' : '0'),
        }))));
}

// ---- The rail's marker -----------------------------------------------------------------------------------------

const railPhase = { download: 'Downloading', check: 'Checking the files', replace: 'Replacing the files' };

// The same state as the card, in the rail's 80 px: shown while a newer release exists (a skipped one too: it is the
// marker), while it installs, once it is installed and when the install failed. Nothing without the updater.
function railContent() {
  const answer = update.checked;
  if (byQuiver() || state.init.updatesReady !== true || !answer?.newer) return null;
  const line = (text, muted = false) => h('span', { class: `rail-update__line${muted ? ' rail-update__line--muted' : ''}` }, text);
  const title = (text) => h('span', { class: 'rail-update__title', id: 'rail-update-title' }, text);
  const action = (label, onclick, extra = '', aria = null) => h('button', { class: `button rail-update__action${extra}`, type: 'button',
    onclick, ...(aria ? { 'aria-label': aria } : {}) }, label);
  switch (update.phase) {
    case 'installing': {
      const p = update.progress;
      const share = p && p.phase === 'download' && p.total > 0 ? `${Math.floor((p.done / p.total) * 100)} %` : '';
      return [icon('download'), title(answer.version),
        h('span', { class: 'rail-update__line', role: 'status' }, p ? railPhase[p.phase] ?? 'Working' : 'Starting'),
        progressBar(p), share ? line(share, true) : null];
    }
    case 'ready':
      return [icon('check-circle'), title(answer.version), line('Installed'), action('Restart', restartLauncher)];
    case 'failed':
      return [icon('error'), title('Update failed'), line('Your files are unchanged.', true),
        action('Try again', () => install(answer)),
        action('GitHub', () => call('open', { what: 'releases' }).catch(() => {}), ' rail-update__action--text', 'Get it from GitHub')];
    default:
      return [icon('download'), title(answer.version), line('is out'), line(`You have ${state.init.version}`, true),
        action('Update', () => offerUpdate(answer), '', `Update now to version ${answer.version}`)];
  }
}

function repaintRail() {
  const rail = document.getElementById('rail-update');
  if (!rail) return;
  const content = railContent();
  rail.hidden = !content;
  rail.className = `rail-update${update.phase === 'failed' ? ' rail-update--error' : update.phase === 'installing' ? '' : ' rail-update--strong'}`;
  rail.setAttribute('aria-labelledby', 'rail-update-title');
  clear(rail);
  if (content) rail.append(...content.filter(Boolean));
}

function repaint() {
  document.getElementById('update-card')?.replaceWith(updateCard());
  repaintRail();
}

// ---- Start ---------------------------------------------------------------------------------------------------

// After an update (--updated) the page says so once; the check itself runs unless turned off. A page reloaded while
// an install runs shows it as running (the progress events keep coming); nothing to check then.
export function startUpdates(init, testMode) {
  if (init.updated) snackbar(`Updated to version ${init.version}`);
  if (init.installing) {
    update.phase = 'installing';
    return;
  }
  if (!testMode && !byQuiver() && init.updatesReady === true && state.settings['Launcher.CheckUpdates'] !== '0') checkForUpdate({ quiet: true });
}
