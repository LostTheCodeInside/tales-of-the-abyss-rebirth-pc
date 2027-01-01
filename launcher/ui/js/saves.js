// The Saves page. One file per save (the default): a card for each save with its picture, place, party, play time and gald, and
// the backup sets with SHA-256 manifests (saves.cpp). The memory-card layout (cards, slots, save states) is only drawn for the
// hidden [Game] SaveFormat = card. Nothing here runs while the game may be writing the card.
import { cardFolder, gameName, state } from './app.js';
import { call } from './bridge.js';
import { h, icon, clear, snackbar, dialog, paragraphs, bytes, when, plural, host } from './ui.js';

let data = null;
let loadedFor = '';
let job = '';
let section = null;

// The format in toa.ini ([Game] SaveFormat, default toasave; card is a hidden option) decides what the page shows (savedata\\ or the
// cards): data read under the other choice is dropped, so the page reads again instead of showing the old layout until the reply arrives.
export const wantedFormat = () => (state.settings['Game.SaveFormat'] === 'card' ? 'card' : 'toasave');

// What Back up now copies (saves.cpp collect): savedata\SLUS-21386\, memcards\ and the F5 save states, each when it is there.
// Without the Saves page's data (before it has loaded) it names what the save format writes. Empty mc0\ / mc1\ folders do not count.
export function backupText(format, saves = null) {
  const card = format === 'card';
  const parts = [];
  const savedata = `savedata${host.sep} (your saves)`;
  const cards = `${cardFolder()}${host.sep} (${card ? 'your memory cards' : 'the memory card files'})`;
  if (!saves) parts.push(card ? cards : savedata);
  else {
    if (saves.savedata?.exists || !card) parts.push(savedata);
    if (card || saves.cards?.some((c) => c.exists) || saves.folders?.some((f) => f.files > 0)) parts.push(cards);
    if (card && saves.savedata?.exists) parts.reverse();
  }
  if (saves?.states?.length) parts.push('the F5 save states');
  const list = parts.length > 1 ? `${parts.slice(0, -1).join(', ')} and ${parts[parts.length - 1]}` : parts[0];
  return `A backup copies ${list}, and checks every copy.`;
}

// The Saves page's data for the format toa.ini asks for, or null before it has loaded (the Tools page reads it too).
export const savesData = () => (data && loadedFor === wantedFormat() ? data : null);

export async function refreshSaves() {
  const wanted = wantedFormat();
  try {
    data = await call('saves', {}, 0);
    loadedFor = wanted;
  } catch (error) {
    if (!job) snackbar(error.message);
  }
  if (state.page === 'saves') render();
}

async function runJob(label, command, args = {}) {
  if (job) return null;
  job = label;
  render();
  try {
    return await call(command, args, 0);
  } catch (error) {
    snackbar(error.message);
    return null;
  } finally {
    job = '';
    await refreshSaves();
  }
}

async function backupNow() {
  const result = await runJob('Backing up and checking the copies…', 'backup');
  if (result) snackbar(`Backup ${result.name}: ${plural(result.files, 'file')}, ${bytes(result.bytes)}, checked`);
}

// ---- Import PCSX2 saves (save_import.cpp) ----------------------------------------------------------------------------
async function importSaves() {
  if (wantedFormat() === 'card') {
    await dialog({
      title: 'Not available with memory card files',
      iconName: 'info',
      body: paragraphs('The game keeps its saves on a memory card file here (SaveFormat = card in toa.ini). To use saves from PCSX2, copy its card file into the game\'s folder instead.'),
      actions: [{ label: 'OK', value: null, kind: 'filled', autofocus: true }],
      dismissValue: null,
    });
    return;
  }
  const kind = await dialog({
    title: 'Import PCSX2 saves',
    iconName: 'download',
    body: paragraphs('Choose a memory card file (.ps2) or a .psu save. For a PCSX2 folder card or a single save folder, choose Folder.',
      'The saves of this game are copied in. Nothing you have is replaced, and the source is only read.'),
    actions: [
      { label: 'Cancel', value: null },
      { label: 'Folder', value: 'folder' },
      { label: 'File', value: 'file', kind: 'filled', autofocus: true },
    ],
    dismissValue: null,
  });
  if (!kind) return;
  const result = await runJob('Reading and importing the saves…', 'importSaves', { kind });
  if (result && !result.cancelled) await importResult(result);
}

// The number the game's Load list shows for a save: the list starts at 1, the folder names at 0.
const saveNumber = (slot) => slot + 1;

// The card folders that are not numbered saves: the progress shared by all saves (BASLUS-21386_TOASYS) and the game's second
// folder of it (BASLUS-21386TOASB000, same system icon). The JP disc's names end the same way.
const sharedTitle = (name) => /_TOASYS$/.test(name) ? 'Progress shared by all saves'
  : /TOASB\d{3}$/.test(name) ? 'Progress shared by all saves · second folder' : '';

// What happened to one save: its name, and the line below it.
function importLine(item) {
  const number = item.status === 'skipped' || item.to < 0 ? item.from : item.to;
  const title = number >= 0 ? `No. ${saveNumber(number)}${item.place ? ` · ${item.place}` : ''}` : sharedTitle(item.name) || item.name;
  const moved = item.from >= 0 && item.to >= 0 && item.from !== item.to;
  const text = {
    imported: !moved ? 'Imported'
      : item.autosave ? `Imported. No. ${saveNumber(item.from)} is kept for autosave, so it got No. ${saveNumber(item.to)}.`
        : `Imported. No. ${saveNumber(item.from)} is another save here, so it got No. ${saveNumber(item.to)}.`,
    same: moved ? `Already here as No. ${saveNumber(item.to)}` : 'Already here',
    aside: 'You already have this, so yours stays in use. To change to the imported one, choose "Use this one" on this page.',
    skipped: `Not imported: ${item.reason}`,
  }[item.status];
  return h('div', { class: 'item' },
    icon({ imported: 'check', same: 'save', aside: 'history', skipped: 'warning' }[item.status]),
    h('div', {}, h('div', { class: 'item__title' }, title), h('div', { class: 'item__meta' }, text)), null);
}

async function importResult(result) {
  const items = result.items ?? [];
  const saves = items.filter((item) => item.status === 'imported' && item.to >= 0).length;
  const added = items.some((item) => item.status === 'imported' || item.status === 'aside');
  const shared = items.some((item) => item.to < 0 && sharedTitle(item.name) && (item.status === 'imported' || item.status === 'aside'));
  const notes = [];
  if (!items.length) {
    notes.push(result.cardInFolder
      ? `${result.source} holds memory card files. Import again and choose File to pick one.`
      : `There are no saves of this game in ${result.source}.`);
  }
  if (result.others) notes.push(`${plural(result.others, 'save')} of other games ${result.others === 1 ? 'was' : 'were'} left out.`);
  if (result.backup) notes.push('Your saves were backed up first (see Backups).');
  const order = ['imported', 'aside', 'skipped', 'same'];
  await dialog({
    title: saves ? `${plural(saves, 'save')}${shared ? ' and shared progress' : ''} imported` : added ? 'Shared progress imported' : 'Nothing to import',
    iconName: added ? 'check' : 'info',
    body: [
      items.length ? h('div', { class: 'import-list' }, [...items]
        .sort((a, b) => order.indexOf(a.status) - order.indexOf(b.status) || a.to - b.to || a.from - b.from).map(importLine)) : null,
      ...paragraphs(...notes),
    ].filter(Boolean),
    actions: [{ label: 'Done', value: null, kind: 'filled', autofocus: true }],
    dismissValue: null,
  });
}

function backupDate(name) {
  const match = /^(\d{4})-(\d{2})-(\d{2})_(\d{2})-(\d{2})-(\d{2})/.exec(name);
  if (!match) return name;
  const [, y, mo, d, hh, mm, ss] = match.map(Number);
  return when(new Date(y, mo - 1, d, hh, mm, ss).getTime());
}

// A blank card (never formatted, all 0xFF) is formatted by the launcher: nothing on it can be lost.
async function formatCard(card) {
  const choice = await dialog({
    title: `Format memory card ${card.slot}?`,
    iconName: 'warning',
    body: paragraphs(`${card.file ?? 'The card'} has never been formatted, so it holds nothing. Formatting makes it an empty card the game can save to.`),
    actions: [
      { label: 'Cancel', value: false, autofocus: true },
      { label: 'Format card', value: true, kind: 'filled' },
    ],
  });
  if (!choice) return;
  const result = await runJob('Formatting the card…', 'formatCard', { slot: card.slot });
  if (result) snackbar(`Memory card ${result.slot} is formatted and empty`);
}

async function restore(backup) {
  const choice = await dialog({
    title: 'Restore this backup?',
    iconName: 'history',
    body: paragraphs(
      `${backupDate(backup.name)} · ${plural(backup.files, 'file')} · ${bytes(backup.bytes)}`,
      'Every file is checked against the backup\'s SHA-256 list first. Then your current saves are backed up, and the backup\'s files replace them.'),
    actions: [
      { label: 'Cancel', value: false, autofocus: true },
      { label: 'Restore', value: true, kind: 'filled' },
    ],
  });
  if (!choice) return;
  const result = await runJob('Checking and restoring…', 'restore', { name: backup.name });
  if (result) {
    snackbar(result.safetyBackup
      ? `Restored. The saves it replaced are in backups\\${result.safetyBackup}.`
      : `Restored ${plural(result.files, 'file')}.`);
  }
}

async function resumeFrom(name) {
  try {
    await call('play', { resume: true, state: name });
  } catch (error) {
    snackbar(error.message);
  }
}

// A memory card drawn as the card itself: the connector edge on top, and the body filled from the bottom by the space in use.
function usedShare(card) {
  return card.capacity ? Math.min(1, Math.max(0, (card.capacity - card.free) / card.capacity)) : 0;
}

function cardGlyph(card, extra = '') {
  const live = card.exists && card.formatted && !card.error;
  const fill = h('div', { class: 'mc__fill' });
  fill.style.height = `${(usedShare(card) * 100).toFixed(1)}%`;
  return h('div', { class: `mc ${extra} ${card.exists ? '' : 'is-empty'} ${card.exists && !live ? 'is-bad' : ''}`, 'aria-hidden': 'true' },
    h('div', { class: 'mc__body' }, live ? fill : null, h('span', { class: 'mc__slot' }, String(card.slot))));
}

function cardMeter(card) {
  let caption = 'no card';
  if (card.exists) {
    if (card.error) caption = 'cannot be read';
    else if (card.blank || !card.formatted) caption = 'not formatted';
    else caption = `${bytes(card.capacity - card.free)} of ${bytes(card.capacity)}`;
  }
  return h('div', { class: 'meter', role: 'img', 'aria-label': `Memory card ${card.slot}: ${caption}` },
    cardGlyph(card),
    h('div', { class: 'meter__caption' }, h('span', { class: 'meter__name' }, `Slot ${card.slot}`), caption));
}

const oneFile = () => data?.format === 'toasave';

function ledger() {
  const saves = oneFile() ? (data.savedata?.saves?.length ?? 0) : data.cards.reduce((sum, card) => sum + (card.saves?.length ?? 0), 0);
  const where = oneFile() ? `in savedata${host.sep}` : 'on the cards';
  const backups = data.backups ?? [];
  const cell = (count, label) => h('div', { class: 'ledger__cell' }, h('span', { class: 'ledger__count' }, String(count)), label);
  return h('div', { class: 'ledger' },
    cell(saves, saves === 1 ? `save ${where}` : `saves ${where}`),
    cell((data.states ?? []).length, (data.states ?? []).length === 1 ? 'save state' : 'save states'),
    cell(backups.length, backups.length ? `${backups.length === 1 ? 'backup' : 'backups'}, last ${backupDate(backups[0].name)}` : 'backups yet'));
}

function slotCard(card) {
  const title = `Memory card ${card.slot}`;
  if (!card.exists) {
    return h('div', { class: 'card slot slot--empty' },
      h('div', { class: 'slot__head' },
        cardGlyph(card, 'mc--small'),
        h('div', {}, h('div', { class: 'slot__title' }, title),
          h('div', { class: 'slot__meta' }, card.slot === 1 ? 'No card yet: the game makes Mcd001.ps2 when it starts.' : 'Empty slot (no Mcd002.ps2).'))));
  }
  let content;
  if (card.blank) {
    content = h('div', { class: 'notice notice--warning' }, icon('warning'),
      h('div', {}, h('div', { class: 'notice__title' }, 'Not formatted'),
        'The game reports no memory card until this file is formatted. It has never been used, so formatting loses nothing.'),
      h('button', {
        class: 'button button--tonal button--small', type: 'button', disabled: Boolean(data?.locked) || Boolean(job) || state.running,
        onclick: () => formatCard(card),
      }, 'Format card'));
  } else if (card.error) {
    content = h('div', { class: 'notice notice--error' }, icon('error'),
      h('div', {}, h('div', { class: 'notice__title' }, 'This card cannot be read'), card.error), null);
  } else if (!card.saves.length) {
    content = h('div', { class: 'empty-line' }, 'Formatted, no saves yet.');
  } else {
    content = card.saves.map((save) => h('div', { class: 'save-item' },
      h('div', {},
        h('div', { class: 'save-item__title' }, save.title || save.folder),
        h('div', { class: 'save-item__sub' }, [save.subtitle, save.title ? save.folder : ''].filter(Boolean).join(' · '))),
      h('div', { class: 'save-item__when' }, save.modified ? when(Date.parse(save.modified)) : '', h('br'), bytes(save.bytes))));
  }
  return h('div', { class: 'card slot' },
    h('div', { class: 'slot__head' },
      cardGlyph(card, 'mc--small'),
      h('div', {},
        h('div', { class: 'slot__title' }, title),
        h('div', { class: 'slot__meta' }, card.formatted
          ? `${card.file} · written ${when(card.modified)}`
          : `${card.file} · ${bytes(card.bytes)}`))),
    content);
}

function playTime(seconds) {
  const s = Math.max(0, Math.floor(seconds));
  const pad = (n) => String(n).padStart(2, '0');
  return `${Math.floor(s / 3600)}:${pad(Math.floor((s % 3600) / 60))}:${pad(s % 60)}`;
}

// Save format "One file per save": the game's saves are the files of savedata\SLUS-21386.
function saveDataCard() {
  const folder = data.savedata ?? {};
  const saves = folder.saves ?? [];
  const content = !folder.exists
    ? h('div', { class: 'empty-line' }, `No savedata${host.sep} folder yet: the game makes it when it starts, and copies in the saves of Mcd001.ps2.`)
    : !saves.length
      ? h('div', { class: 'empty-line' }, 'No saves yet.')
      : saves.map((save) => {
        const detail = [save.playTime >= 0 ? `Time ${playTime(save.playTime)}` : '', save.gald >= 0 ? `${save.gald.toLocaleString('en-US')} gald` : '',
          (save.party ?? []).map((member) => `${member.name} Lv ${member.level}`).join(', ')].filter(Boolean).join(' · ');
        return h('div', { class: 'save-item' },
          h('div', {},
            h('div', { class: 'save-item__title' }, save.place || `Save ${saveNumber(save.slot)}`),
            h('div', { class: 'save-item__sub' }, [`No. ${saveNumber(save.slot)}`, save.autosave ? 'Autosave' : '', detail].filter(Boolean).join(' · '))),
          h('div', { class: 'save-item__when' }, save.modified ? when(save.modified) : '', h('br'), bytes(save.bytes)));
      });
  return h('div', { class: 'card slot' },
    h('div', { class: 'slot__head' },
      icon('folder'),
      h('div', {},
        h('div', { class: 'slot__title' }, 'Saves, one file per save'),
        h('div', { class: 'slot__meta' }, `${folder.folder ?? `savedata${host.sep}${state.disc?.release?.serial ?? 'SLUS-21386'}`} · ${plural(folder.files ?? 0, 'file')} · ${bytes(folder.bytes ?? 0)}`)),
      h('button', { class: 'icon-button', type: 'button', 'aria-label': 'Open the savedata folder', title: 'Open savedata folder', onclick: () => open('savedata') }, icon('folder'))),
    content,
    h('p', { class: 'muted small saves-note' }, 'Memory card 1 below is not written in this format: it was read once, when the game first started this way. The card file is left as it is; saves made here are not on it. Back up now copies them.'));
}

function statesCard() {
  const states = data.states ?? [];
  return h('div', { class: 'card table-card' },
    h('div', { class: 'table-card__head' },
      h('span', { class: 'table-card__title' }, 'Save states'),
      h('button', { class: 'icon-button', type: 'button', 'aria-label': 'Open the states folder', title: 'Open folder', onclick: () => open('states') }, icon('folder'))),
    states.length ? states.map((item) => h('div', { class: 'item' },
      icon('history'),
      h('div', {},
        h('div', { class: 'item__title mono' }, item.name),
        h('div', { class: 'item__meta' }, `${when(item.modified)} · ${bytes(item.bytes)}`)),
      h('button', {
        class: 'button button--tonal button--small', type: 'button', disabled: state.running || Boolean(job),
        onclick: () => resumeFrom(item.name),
      }, icon('play', 'icon--sm'), 'Play from here')))
      : h('div', { class: 'item' }, icon('info'), h('div', { class: 'item__meta' }, 'F5 in the game saves a state, F9 loads it.'), null));
}

function backupsCard() {
  const backups = data.backups ?? [];
  return h('div', { class: 'card table-card' },
    h('div', { class: 'table-card__head' },
      h('span', { class: 'table-card__title' }, 'Backups'),
      h('button', { class: 'icon-button', type: 'button', 'aria-label': 'Open the backups folder', title: 'Open folder', onclick: () => open('backups') }, icon('folder'))),
    backups.length ? backups.map((backup) => h('div', { class: 'item' },
      icon('backup'),
      h('div', {},
        h('div', { class: 'item__title' }, backupDate(backup.name), backup.name.includes('_before-') ? h('span', { class: 'muted small' }, backup.name.includes('_before-import') ? ' · before an import' : ' · before a restore') : null),
        h('div', { class: 'item__meta' }, `${plural(backup.files, 'file')} · ${bytes(backup.bytes)} · SHA-256 list`)),
      h('button', {
        class: 'button button--outlined button--small', type: 'button', disabled: Boolean(data.locked) || Boolean(job),
        onclick: () => restore(backup),
      }, 'Restore')))
      : h('div', { class: 'item' }, icon('info'), h('div', { class: 'item__meta' }, `No backups yet. ${backupText(data?.format ?? wantedFormat(), data)}`), null));
}

// ---- One file per save --------------------------------------------------------------------------------------------
// The picture of a save (320x224 PNG next to the save file, taken at the spot before the menu opened) comes by its own command so
// the page never loads every picture at once; a save without one shows a plain placeholder. Cached by slot + save time.
const pictures = new Map();

function pictureKey(save) {
  return `${save.slot}:${save.modified ?? ''}`;
}

function loadPicture(save, frame) {
  if (!save.thumb) return;
  const key = pictureKey(save);
  const show = (src) => {
    if (!src) return; // a kept picture comes before the frame is in the page
    frame.prepend(h('img', { class: 'save-card__img', src, alt: '', draggable: 'false' }));
    frame.classList.add('has-picture');
  };
  if (pictures.has(key)) {
    show(pictures.get(key));
    return;
  }
  call('thumb', { slot: save.slot }, 0).then((reply) => {
    const src = reply?.png ? `data:image/png;base64,${reply.png}` : '';
    pictures.set(key, src);
    show(src);
  }).catch(() => {}); // not kept: asked again when the page is drawn again
}

function savePicture(save) {
  const frame = h('div', { class: 'save-card__frame' },
    h('div', { class: 'save-card__empty' }, icon('save'), h('span', {}, 'No picture')),
    h('span', { class: 'save-card__no' }, [`No. ${saveNumber(save.slot)}`, save.autosave ? 'Autosave' : ''].filter(Boolean).join(' · ')));
  loadPicture(save, frame);
  return frame;
}

function memberChip(member) {
  return h('li', { class: 'chip-tonal' }, member.name, h('span', { class: 'chip-tonal__level' }, `Lv ${member.level}`));
}

function saveCard(save) {
  const facts = [save.playTime >= 0 ? playTime(save.playTime) : '', save.gald >= 0 ? `${save.gald.toLocaleString('en-US')} gald` : ''].filter(Boolean);
  return h('article', { class: 'card save-card' },
    savePicture(save),
    h('div', { class: 'save-card__body' },
      h('h3', { class: 'save-card__place' }, save.place || `Save ${saveNumber(save.slot)}`),
      save.party?.length ? h('ul', { class: 'save-card__party', 'aria-label': 'Party' }, save.party.map(memberChip)) : null,
      h('div', { class: 'save-card__facts' },
        facts.length ? h('span', {}, facts.join(' · ')) : null,
        h('span', { class: 'save-card__when' }, save.modified ? when(save.modified) : ''))));
}

// ---- System data kept aside (sf3) -----------------------------------------------------------------------------------------------
// When the memory card's system data differed from the one savedata already had, the import kept the card's copy next to it instead
// of dropping it. The one in use stays; this offers the other. The one it replaces is kept too, so the switch can be undone.
function parkedLabel(item) {
  if (item.kind === 'card') {
    const written = item.cardModified ? ` Written on the card ${item.cardModified}.` : '';
    return `The copy from ${item.card || 'the memory card'}.${written}`;
  }
  return `The system data that was in use before the last switch (${when(item.modified)}).`;
}

async function swapSystem(item) {
  const choice = await dialog({
    title: 'Use this system data?',
    iconName: 'history',
    body: paragraphs(
      parkedLabel(item),
      'The system data now in use is kept next to it, so you can switch back from this page. Your saves are not touched.'),
    actions: [
      { label: 'Cancel', value: false, autofocus: true },
      { label: 'Use this one', value: true, kind: 'filled' },
    ],
  });
  if (!choice) return;
  const result = await runJob('Switching the system data…', 'swapSystem', { file: item.file });
  if (result) snackbar(result.kept ? 'Switched. The system data that was in use is kept aside: switch back from here any time.' : 'Switched.');
}

function parkedNotice(disabled) {
  const parked = data?.savedata?.parked ?? [];
  if (!parked.length) return null;
  const fromCard = parked.some((item) => item.kind === 'card');
  return h('div', { class: 'card parked-card' },
    h('div', { class: 'parked-card__head' }, icon('history'),
      h('div', {},
        h('div', { class: 'notice__title' }, fromCard ? 'System data from your memory card is kept aside' : 'Other system data is kept aside'),
        h('div', { class: 'item__meta' },
          fromCard
            ? 'Your memory card had its own system data (totals across your saves), and so did this new setup. The one in use stays; if the card\'s copy holds more progress, use it.'
            : 'The system data you switched away from. Switch back if the other one was better.'))),
    parked.map((item) => h('div', { class: 'item parked-card__row' },
      h('div', {}, h('div', { class: 'item__title' }, item.kind === 'card' ? 'From the memory card' : 'Previously in use'),
        h('div', { class: 'item__meta' }, parkedLabel(item), ` ${bytes(item.bytes)}`)),
      h('button', { class: 'button button--tonal', type: 'button', disabled, onclick: () => swapSystem(item) }, 'Use this one'))));
}

function savesGrid() {
  const folder = data.savedata ?? {};
  const saves = folder.saves ?? [];
  if (!folder.exists || !saves.length) {
    return h('div', { class: 'card save-empty' }, icon('save'),
      h('div', {}, h('div', { class: 'save-empty__title' }, 'No saves yet'),
        h('div', { class: 'item__meta' }, 'Save in the game from the camp menu: each save appears here with a picture of where it was made.')));
  }
  return h('div', { class: 'save-grid' }, saves.map(saveCard));
}

function savedataLedger() {
  const saves = data.savedata?.saves?.length ?? 0;
  const backups = data.backups ?? [];
  const cell = (count, label) => h('div', { class: 'ledger__cell' }, h('span', { class: 'ledger__count' }, String(count)), label);
  return h('div', { class: 'ledger' },
    cell(saves, saves === 1 ? 'save' : 'saves'),
    cell(backups.length, backups.length ? `${backups.length === 1 ? 'backup' : 'backups'}, last ${backupDate(backups[0].name)}` : 'backups yet'));
}

function renderSavedata(disabled, locked) {
  return [
    h('header', { class: 'banner banner--saves' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline' }, h('span', { class: 'serial' }, `savedata${host.sep}`), `One file per save, next to ${gameName()}`),
        h('h1', { id: 'saves-title' }, 'Saves'),
        data ? savedataLedger() : null,
        h('div', { class: 'banner__actions' },
          h('button', { class: 'button button--filled', type: 'button', disabled, onclick: backupNow }, icon('backup'), 'Back up now'),
          h('button', { class: 'button button--tonal', type: 'button', disabled, onclick: importSaves }, icon('download'), 'Import PCSX2 saves'),
          h('button', { class: 'icon-button', type: 'button', 'aria-label': 'Open the savedata folder', title: 'Open savedata folder', onclick: () => open('savedata') }, icon('folder'))))),
    locked ? h('div', { class: 'notice notice--warning' }, icon('warning'), h('div', {}, locked), null) : null,
    job ? h('div', { class: 'card job' }, h('span', {}, job), h('div', { class: 'progress', role: 'progressbar', 'aria-label': job })) : null,
    data ? h('div', { class: 'saves-stack' }, parkedNotice(disabled), savesGrid(), backupsCard(),
      h('p', { class: 'muted small saves-note' }, 'Every backup keeps a SHA-256 list. It is checked when the backup is made and again before a restore.'))
      : h('div', { class: 'card job' }, h('span', {}, 'Reading the saves…'), h('div', { class: 'progress' })),
  ].filter(Boolean);
}


async function open(what) {
  try {
    await call('open', { what });
  } catch (error) {
    snackbar(error.message);
  }
}

function render() {
  section = document.getElementById('page-saves');
  if (!section || !state.init) return;
  if (data && loadedFor !== wantedFormat()) data = null;
  const locked = data?.locked || (state.running ? 'Close the game first: it may be writing the memory card.' : '');
  const disabled = Boolean(locked) || Boolean(job) || !data;
  if (oneFile()) {
    clear(section).append(...renderSavedata(disabled, locked));
    return;
  }
  clear(section).append(...[
    h('header', { class: 'banner banner--saves' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline' }, h('span', { class: 'serial' }, oneFile() ? `savedata${host.sep}` : `${cardFolder()}${host.sep}`), oneFile() ? `Saves and save states, next to ${gameName()}` : `Memory cards and save states, next to ${gameName()}`),
        h('h1', { id: 'saves-title' }, 'Saves'),
        data ? ledger() : null,
        h('div', { class: 'banner__actions' },
          h('button', { class: 'button button--filled', type: 'button', disabled, onclick: backupNow }, icon('backup'), 'Back up now'),
          h('button', { class: 'button button--tonal', type: 'button', disabled, onclick: importSaves }, icon('download'), 'Import PCSX2 saves'),
          h('button', { class: 'icon-button', type: 'button', 'aria-label': 'Open the memory card folder', title: `Open ${cardFolder()} folder`, onclick: () => open('memcards') }, icon('folder')))),
      data ? h('div', { class: 'meters' }, data.cards.map(cardMeter)) : null),
    locked ? h('div', { class: 'notice notice--warning' }, icon('warning'), h('div', {}, locked), null) : null,
    job ? h('div', { class: 'card job' }, h('span', {}, job), h('div', { class: 'progress', role: 'progressbar', 'aria-label': job })) : null,
    data ? h('div', { class: 'saves-layout' },
      h('div', { class: 'saves-grid' }, oneFile() ? saveDataCard() : null, data.cards.map(slotCard),
        data.folders?.length ? h('p', { class: 'muted small' },
          `Older folder cards, backed up too: ${data.folders.map((folder) => `${folder.name} (${plural(folder.files, 'file')})`).join(', ')}.`) : null),
      h('div', { class: 'saves-side' }, statesCard(), backupsCard(),
        h('p', { class: 'muted small saves-note' }, 'Every backup keeps a SHA-256 list. It is checked when the backup is made and again before a restore.')))
      : h('div', { class: 'card job' }, h('span', {}, 'Reading the saves…'), h('div', { class: 'progress' })),
  ].filter(Boolean));
}

export function renderSaves() {
  render();
}

