// The Achievements page (achievements-1224): what the game wrote into achievements.json, next to the built-in list
// (launcher/achievements_json.h). Only shown here. Hidden ones come as a number, without their names.
import { h, clear } from './ui.js';
import { state, rerender } from './app.js';
import { call } from './bridge.js';

let data = null; // the launcher's 'achievements' reply: { groups: [{ id, name, text, marks, hidden, rows }], read }
let loading = false;

export function refreshAchievements() {
  if (loading) return;
  loading = true;
  call('achievements', {}, 0)
    .then((reply) => { data = reply; })
    .catch((error) => { data = { groups: [], error: error.message }; })
    .finally(() => {
      loading = false;
      if (state.page === 'achievements') rerender('achievements');
    });
}

const number = (n) => n.toLocaleString('en-US');

// "Today", "2 Nov", "2 Nov 2025"; one that an earlier save brought along has no day of its own.
function day(row) {
  if (row.old) return 'Earlier save';
  const when = new Date(row.at * 1000), now = new Date();
  if (!(row.at > 0) || Number.isNaN(when.getTime())) return 'Earned';
  if (when.toDateString() === now.toDateString()) return 'Today';
  return when.toLocaleDateString('en-GB', { day: 'numeric', month: 'short', ...(when.getFullYear() === now.getFullYear() ? {} : { year: 'numeric' }) });
}

const got = (row) => row.at !== undefined;
const part = (row) => (got(row) ? 1 : row.target ? row.have / row.target : 0);

function seal(row) {
  const mark = h('span', { class: `seal${got(row) ? ' is-got' : ''}`, 'aria-hidden': 'true' });
  mark.style.setProperty('--part', part(row));
  return mark;
}

const line = (row) => h('div', { class: `row feat${got(row) ? ' is-got' : ''}` }, seal(row),
  h('div', {}, h('div', { class: 'row__title' }, row.name), h('div', { class: 'row__supporting' }, row.text)),
  h('div', { class: 'feat__end' }, got(row) ? day(row) : row.target ? [h('b', {}, number(row.have)), ` of ${number(row.target)}`] : row.fresh ? 'Counts from now on' : ''));

const hiddenLine = (count) => h('div', { class: 'row feat' }, h('span', { class: 'seal seal--hidden', 'aria-hidden': 'true' }),
  h('div', {}, h('div', { class: 'row__title' }, `${count} hidden`), h('div', { class: 'row__supporting' }, 'You see the name once you have earned it.')),
  h('div', { class: 'feat__end' }));

const header = (id, title, text, end) => h('div', { class: 'card-header feat-head', id }, h('h2', { class: 'subheader' }, title),
  text ? h('p', { class: 'card-header__line' }, text) : null, end ? h('span', { class: 'feat-head__count' }, end) : null);

function groupCard(group) {
  const rows = [...group.rows].sort((a, b) => Number(got(b)) - Number(got(a)));
  return [header(`ach-${group.id}`, group.name, group.text, `${group.marks.filter(Boolean).length} of ${group.marks.length}`),
    h('div', { class: 'card list' }, ...rows.map(line), group.hidden ? hiddenLine(group.hidden) : null)];
}

export function renderAchievements(section) {
  if (!data) refreshAchievements();
  const groups = data?.groups ?? [], marks = groups.flatMap((group) => group.marks), rows = groups.flatMap((group) => group.rows);
  const next = rows.filter((row) => !got(row) && row.have > 0).sort((a, b) => part(b) - part(a)).slice(0, 3);
  const trouble = data?.error ? 'The launcher could not read the list. Close it and open it again.'
    : data?.read === false ? 'What you have earned could not be read (achievements.json in your data folder). It is left as it is.' : '';
  clear(section).append(
    h('header', { class: 'banner' }, h('div', { class: 'banner__text' },
      h('div', { class: 'banner__overline' }, marks.length ? h('span', { class: 'serial' }, `${marks.filter(Boolean).length} of ${marks.length}`) : null,
        trouble || 'Earned in any save, on either disc. They stay yours when a save is deleted. Nothing is earned while a cheat or a multiplier is on.'),
      h('h1', { id: 'achievements-title' }, 'Achievements'),
      h('div', { class: 'feat-map' }, ...groups.map((group) => h('button', { class: 'feat-map__group', type: 'button',
        'aria-label': `${group.name}: ${group.marks.filter(Boolean).length} of ${group.marks.length}`,
        onclick: () => document.getElementById(`ach-${group.id}`)?.scrollIntoView({ behavior: 'smooth', block: 'start' }) },
      h('span', { class: 'feat-map__ticks', 'aria-hidden': 'true' }, ...group.marks.map((mark) => h('i', { class: mark ? 'is-got' : '' }))),
      h('span', { 'aria-hidden': 'true' }, group.name)))))),
    ...(next.length ? [header('ach-next', 'Closest', 'What you will reach next if you keep going.'), h('div', { class: 'card list' }, ...next.map(line))] : []),
    ...groups.flatMap(groupCard));
}
