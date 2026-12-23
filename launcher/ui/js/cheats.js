// The Cheats page (cheats-1211): toa.ini [Cheats] Builtin (ids of cheats/builtin.pnach, next to the game) and Files (the
// player's own .pnach files in the cheats folder). toa.exe reads the section when it starts (src/cheats.cpp); the page
// only edits its keys, through the same save as the Settings page (app.js setSetting).
import { state, setSetting, rerender, open, go } from './app.js';
import { call } from './bridge.js';
import { h, icon, clear, host } from './ui.js';

const GROUPS = [
  ['Misc', 'Misc', 'Money, grade, titles and artes.'],
  ['Items', 'Items', 'Fills the bag. Key items are left alone.'],
  ['Battle', 'Battle', 'Overlimit and experience.'],
  ['Records', 'Records', 'The numbers on the records screen.'],
];

let data = null; // the launcher's 'cheats' reply: { builtin: [{ id, group, name, note, choice }], files: [names], folder, max }
let loading = false;

export function refreshCheats() {
  if (loading) return;
  loading = true;
  call('cheats', {}, 0)
    .then((reply) => { data = reply; })
    .catch((error) => { data = { builtin: [], files: [], folder: '', max: 32, error: error.message }; })
    .finally(() => {
      loading = false;
      if (state.page === 'cheats' || state.page === 'play') rerender(state.page);
    });
}

const items = (key) => (state.settings[key] ?? '').split(/[,;]/).map((item) => item.trim()).filter(Boolean);

// Every launcher (Windows, Linux, macOS) answers 'cheats': the rail item, chip and page show everywhere.
// The Japanese disc has its own list (cheats_builtin_jp.inc, Japanese addresses) and keys (cheats-jp).
export const cheatsShown = () => true; // both releases have a list (cheats-jp); the Japanese one uses its own keys
// toa.ini keys of the chosen release: toa_jp reads BuiltinJP / FilesJP, so a USA choice never runs on the Japanese disc.
const key = (k) => `Cheats.${k}${state.disc?.release?.id === 'jp' ? 'JP' : ''}`;

// Battle rewards times N (src/mult_cheats.h), one toa.ini key each.
const FACTORS = ['1', '2', '4', '8', '16'];
const MULTIPLIERS = [
  ['ExpMultiplier', 'Experience', 'EXP for everyone who gets it after a battle.'],
  ['GaldMultiplier', 'Gald', 'Gald won in a battle. It stops at 9,999,999.'],
  ['ArteUsageMultiplier', 'Arte usage', 'Each use of an arte in battle counts this many times.'],
];
const factor = (k) => state.settings[key(k)] ?? '1';
const encountersOff = () => state.settings[key('NoEncounters')] === '1'; // src/mult_cheats.h too
const ownKeysOn = () => MULTIPLIERS.filter(([k]) => factor(k) !== '1').length + Number(encountersOff());

// How many cheats toa.exe will turn on (the Play page's chip). With the list read: known ids, one per choice (the first
// named, as src/cheats_list.h chosen()), and files still in the folder; before that the toa.ini lists as they are.
export function cheatsOn() {
  const ids = items(key('Builtin'));
  const files = items(key('Files'));
  if (!data || data.error) return ids.length + files.length + ownKeysOn();
  const choices = new Set();
  const known = ids.filter((id, index) => {
    const entry = data.builtin.find((e) => e.id === id);
    if (!entry || ids.indexOf(id) !== index) return false;
    if (!entry.choice) return true;
    if (choices.has(entry.choice)) return false;
    choices.add(entry.choice);
    return true;
  });
  return known.length + files.filter((name) => data.files.includes(name) && !data.problems?.[name]).length + ownKeysOn();
}

function setBuiltin(entry, on) {
  let ids = items(key('Builtin')).filter((id) => id !== entry.id);
  if (on) {
    // One pick per choice (the two EXP cheats, the two Capacity Core cheats): turning one on turns the other off.
    if (entry.choice) {
      const rivals = new Set((data?.builtin ?? []).filter((other) => other.choice === entry.choice).map((other) => other.id));
      ids = ids.filter((id) => !rivals.has(id));
    }
    ids.push(entry.id);
  }
  setSetting(key('Builtin'), ids.join(','));
  rerender('cheats');
}

function setFile(name, on) {
  const names = items(key('Files')).filter((item) => item !== name);
  if (on) names.push(name);
  setSetting(key('Files'), names.join(';'));
  rerender('cheats');
}

function cheatSwitch(id, checked, onchange, label) {
  return h('input', {
    class: 'switch', type: 'checkbox', role: 'switch', 'aria-labelledby': label, checked, onchange: (event) => onchange(event.target.checked),
  });
}

function row(label, title, supporting, control) {
  return h('div', { class: 'row' },
    h('div', {},
      h('div', { class: 'row__title', id: label }, title),
      supporting ? h('div', { class: 'row__supporting' }, supporting) : null),
    h('div', { class: 'row__control' }, control));
}

function builtinRow(entry, on) {
  const label = `label-cheat-${entry.id}`;
  const rival = entry.choice ? (data.builtin.find((other) => other.choice === entry.choice && other.id !== entry.id)?.name) : null;
  const supporting = [entry.note, rival ? `Turns off "${rival}".` : ''].filter(Boolean).join(' ');
  return row(label, entry.name, supporting, cheatSwitch(entry.id, on.has(entry.id), (checked) => setBuiltin(entry, checked), label));
}

function multiplierRow([k, title, supporting], held) {
  const name = key(k);
  const label = `label-${name}`;
  const pick = (value) => {
    setSetting(name, value);
    rerender('cheats');
    document.querySelector(`[aria-labelledby="${label}"] [aria-checked="true"]`)?.focus({ preventScroll: true });
  };
  return row(label, title, held ? `No effect now: "${held}" below holds everyone's EXP.` : supporting,
    h('div', { class: 'group', role: 'radiogroup', 'aria-labelledby': label },
      ...FACTORS.map((value) => h('button', {
        class: 'button group__item', type: 'button', role: 'radio', 'aria-checked': String(factor(k) === value), onclick: () => pick(value),
      }, icon('check', 'icon--sm'), `${value}x`))));
}

function multipliersCard(on) {
  const held = data?.builtin?.find((entry) => entry.choice === 'exp' && on.has(entry.id))?.name;
  return card('multipliers', 'Multipliers', 'Battle rewards only. Stacks with the items of the Grade Shop.',
    MULTIPLIERS.map((entry) => multiplierRow(entry, entry[0] === 'ExpMultiplier' ? held : null)));
}

function encountersCard() {
  const label = `label-${key('NoEncounters')}`;
  return card('encounters', 'Encounters', null, [
    row(label, 'No encounters', 'Enemies in towns and dungeons start no battle when they touch you. Story and boss battles still start.',
      cheatSwitch('NoEncounters', encountersOff(), (checked) => {
        setSetting(key('NoEncounters'), checked ? '1' : '0');
        rerender('cheats');
      }, label)),
  ]);
}

function card(id, title, line, rows) {
  return [
    h('header', { class: 'card-header', id: `cheats-${id}` },
      h('h2', { class: 'subheader' }, title), line ? h('p', { class: 'card-header__line' }, line) : null),
    h('div', { class: 'card list' }, rows),
  ];
}

function filesCard() {
  const chosen = items(key('Files'));
  const present = new Set(data.files);
  const names = [...data.files, ...chosen.filter((name) => !present.has(name))];
  const full = chosen.length >= (data.max ?? 32); // toa.ini takes 32 files (config.cpp): more on is refused
  const rows = names.map((name, index) => {
    const label = `label-cheat-file-${index}`;
    const missing = !present.has(name);
    const on = chosen.includes(name);
    const problem = data.problems?.[name];
    const control = cheatSwitch(name, on, (checked) => setFile(name, checked), label);
    if ((full || problem) && !on) control.disabled = true;
    return row(label, name, missing ? 'Not a file in the cheats folder, so the game skips it. Turn it off to remove it from the list.'
      : problem ? `The game cannot use this file: ${problem}.`
        : full && !on ? `Up to ${data.max ?? 32} files at a time.` : null, control);
  });
  if (!rows.length) {
    rows.push(h('div', { class: 'empty-line' },
      `No .pnach files yet. Put them in the cheats${host.sep} folder, then press Refresh.`));
  }
  return card('files', 'Your files', 'PCSX2 .pnach files. Only codes that change game data work; codes that patch the game\'s instructions do nothing here.', rows);
}

export function renderCheats(section) {
  if (!data) refreshCheats();
  const on = new Set(items(key('Builtin')));
  const count = cheatsOn();
  const body = [];
  if (!data) {
    body.push(h('div', { class: 'card job' }, h('span', {}, 'Reading the cheat list…'), h('div', { class: 'progress' })));
  } else {
    if (data.error) {
      body.push(h('div', { class: 'notice notice--error' }, icon('error'),
        h('div', {}, `The launcher could not list the cheats (${data.error}).`)));
    }
    body.push(...multipliersCard(on));
    body.push(...encountersCard());
    for (const [group, title, line] of GROUPS) {
      const entries = data.builtin.filter((entry) => entry.group === group);
      if (entries.length) body.push(...card(group.toLowerCase(), title, line, entries.map((entry) => builtinRow(entry, on))));
    }
    body.push(...filesCard());
  }
  clear(section).append(
    h('header', { class: 'banner' },
      h('div', { class: 'banner__text' },
        h('div', { class: 'banner__overline' }, h('span', { class: 'serial' }, 'toa.ini [Cheats]'),
          'Saved as you change them; the game picks them up the next time it starts.'),
        h('h1', { id: 'cheats-title' }, 'Cheats'),
        h('div', { class: 'banner__actions' },
          count ? h('span', { class: 'chip chip--look' }, icon('check'), `${count} on`) : null,
          h('button', { class: 'button button--outlined', type: 'button', onclick: refreshCheats }, icon('history'), 'Refresh'),
          h('button', {
            class: 'icon-button', type: 'button', 'aria-label': 'Open the cheats folder', title: 'Open cheats folder',
            onclick: () => open('cheats').then(refreshCheats),
          }, icon('folder'))))),
    h('div', { class: 'notice notice--warning' }, icon('warning'),
      h('div', {}, 'Cheats change your save data, and a save made while they are on keeps the change. Back up your saves first.'),
      h('button', { class: 'button button--text', type: 'button', onclick: () => go('saves') }, 'Saves')),
    ...body);
}
