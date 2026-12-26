// Steering the launcher with a gamepad: the D-pad and the left stick move the focus to the nearest control in that direction, A chooses,
// B goes back, LB / RB change the page, left / right move a slider. The Controls page's own pad check (controls.js) is separate.
// The pad does nothing here while the game runs, while the window is not in front, and while Controls waits for a new binding; a
// button that is down when one of these ends counts only after it was let go.
import { on } from './bridge.js';
import { firstPad, padElements, padFamily, padLabel, setHostPad } from './input.js';
import { waitingFor } from './controls.js';
import { state, go } from './app.js';

const ACTIONS = {
  DPadUp: 'up', '-LeftY': 'up', DPadDown: 'down', '+LeftY': 'down', DPadLeft: 'left', '-LeftX': 'left', DPadRight: 'right', '+LeftX': 'right',
  FaceSouth: 'choose', FaceEast: 'back', LeftShoulder: 'previous', RightShoulder: 'next',
};
const DIRECTIONS = ['up', 'down', 'left', 'right'];
const FIRST_REPEAT = 400, REPEAT = 110; // milliseconds

let used = false;        // the pad was used last (not the keyboard or the mouse): the ring and the help line follow it
let timer = 0;
let before = new Set();  // what was down at the last look
let stale = null;        // down since before the pad counted: ignored until let go; null = look first
let wasClosed = false;   // the pad did nothing at the last look
let repeating = '', repeatAt = 0;
let last = null;         // the control the pad was on: { zone, page, name, rect }
let wanted = 0;          // moving up and down keeps to this column
let entering = '';       // a page that was asked for: go into it once it is there

const pane = () => document.getElementById('pane');
const openDialog = () => document.querySelector('dialog[open]');

// ---- The controls and where they are -------------------------------------------------------------------------

const FOCUSABLE = 'a[href], button:not(:disabled), input:not(:disabled), [tabindex="0"]';
const shown = (element) => element.checkVisibility({ visibilityProperty: true }) && element.getBoundingClientRect().width > 0;
const zoneOf = (element) => (element.closest('dialog') ? 'dialog' : element.closest('.rail') ? 'rail' : 'page');
function controls(zone) {
  const root = zone === 'dialog' ? openDialog() : zone === 'rail' ? document.querySelector('.rail') : pane();
  return root ? [...root.querySelectorAll(FOCUSABLE)].filter(shown) : [];
}
const nameOf = (element) => `${element.className.replace(/\s*pad-focus|is-\S+/g, '').trim()}|${element.id || element.getAttribute('aria-labelledby') || ''}|${element.getAttribute('aria-label') || element.textContent.trim()}`;
const overlap = (a0, a1, b0, b1) => Math.min(a1, b1) - Math.max(a0, b0);

// The nearest control of the same zone in a direction. Sideways only within the row; up and down first inside the same card.
function neighbour(from, direction) {
  const r = from.getBoundingClientRect(), all = controls(zoneOf(from)).filter((element) => element !== from).map((element) => ({ element, r: element.getBoundingClientRect() }));
  const middle = (box) => (box.left + box.right) / 2, height = (box) => (box.top + box.bottom) / 2;
  if (direction === 'left' || direction === 'right') {
    const sign = direction === 'right' ? 1 : -1;
    const row = all.filter((c) => sign * (middle(c.r) - middle(r)) > 3 && overlap(c.r.top, c.r.bottom, r.top, r.bottom) > Math.min(c.r.height, r.height) * 0.3);
    return row.sort((a, b) => sign * (middle(a.r) - middle(b.r)) || Math.abs(height(a.r) - height(r)) - Math.abs(height(b.r) - height(r)))[0]?.element ?? null;
  }
  const sign = direction === 'down' ? 1 : -1, gap = (box) => (sign > 0 ? box.top - r.bottom : r.top - box.bottom);
  let column = all.filter((c) => sign * (height(c.r) - height(r)) > 3 && gap(c.r) > -Math.min(c.r.height, r.height) * 0.5);
  const card = from.closest('.card, .hero, .banner'), same = card ? column.filter((c) => card.contains(c.element)) : [];
  if (same.length) column = same;
  else { // out of the card: the one under it, not the neighbour column's
    const box = card?.getBoundingClientRect() ?? r, under = column.filter((c) => { const other = (c.element.closest('.card, .hero, .banner') ?? c.element).getBoundingClientRect(); return overlap(other.left, other.right, box.left, box.right) > 0; });
    if (under.length) column = under;
  }
  const nearest = column.sort((a, b) => gap(a.r) - gap(b.r))[0];
  if (!nearest) return null;
  const aside = (box) => Math.max(box.left - wanted, wanted - box.right, 0);
  return column.filter((c) => overlap(c.r.top, c.r.bottom, nearest.r.top, nearest.r.bottom) > Math.min(c.r.height, nearest.r.height) * 0.5)
    .sort((a, b) => aside(a.r) - aside(b.r) || Math.abs(middle(a.r) - wanted) - Math.abs(middle(b.r) - wanted))[0].element;
}

// ---- The focus ------------------------------------------------------------------------------------------------

function focus(element, keepColumn = false) {
  if (!element) return;
  element.focus({ preventScroll: true });
  const zone = zoneOf(element), first = zone === 'page' && controls('page')[0] === element;
  if (first) pane().scrollTo({ top: 0 }); // the page's heading belongs to its first control
  else element.scrollIntoView({ block: 'nearest', inline: 'nearest' });
  const rect = element.getBoundingClientRect();
  if (!keepColumn) wanted = (rect.left + rect.right) / 2;
  last = { zone, page: state.page, name: nameOf(element), rect };
}

function start(zone) { // where a zone is entered
  const list = controls(zone);
  if (zone === 'rail') return list.find((element) => element.getAttribute('aria-current') === 'page') ?? list[0];
  if (zone === 'dialog') return list.find((element) => element.hasAttribute('autofocus')) ?? list.at(-1);
  return list.find((element) => element.matches('.button--hero')) ?? list[0];
}

// The control the pad is on. The pages are drawn anew after many choices, which drops the focus: then the one with the same name
// nearest to the old place, else the nearest.
function current() {
  const zone = openDialog() ? 'dialog' : null, active = document.activeElement;
  if (active && active !== document.body && active.matches(FOCUSABLE) && (!zone || zoneOf(active) === zone)) return active;
  if (!last || last.page !== state.page || (zone && last.zone !== zone) || (!zone && last.zone === 'dialog')) return null;
  const far = (element) => { const r = element.getBoundingClientRect(); return Math.hypot(r.left - last.rect.left, r.top - last.rect.top); };
  const list = controls(last.zone).sort((a, b) => far(a) - far(b));
  return list.find((element) => nameOf(element) === last.name) ?? list[0] ?? null;
}

function setUsed(value) {
  if (used === value) return;
  used = value;
  document.activeElement?.classList.toggle('pad-focus', used && document.activeElement !== document.body);
  document.dispatchEvent(new CustomEvent('input-used'));
}

// ---- What the buttons do ----------------------------------------------------------------------------------------

function scroll(direction) {
  const box = openDialog()?.querySelector('.notes, .import-list') ?? openDialog() ?? pane();
  box.scrollBy({ top: direction === 'down' ? 120 : -120 });
}

function move(direction) {
  const from = current();
  if (!from) { focus(start(openDialog() ? 'dialog' : 'page')); return; }
  if (from !== document.activeElement) focus(from);
  const sideways = direction === 'left' || direction === 'right';
  if (sideways && from.matches('input[type="range"], input[type="number"]')) {
    const value = from.value;
    if (direction === 'right') from.stepUp(); else from.stepDown();
    if (from.value !== value) for (const type of ['input', 'change']) from.dispatchEvent(new Event(type, { bubbles: true }));
    return;
  }
  const zone = zoneOf(from);
  if (zone === 'rail' && sideways) {
    if (direction === 'right') focus(start('page'));
    return;
  }
  const to = neighbour(from, direction);
  if (to) focus(to, !sideways);
  else if (sideways) { if (direction === 'left' && zone === 'page') focus(start('rail')); }
  else if (zone !== 'rail') {
    const undo = direction === 'down' && document.querySelector('#snackbar:not([hidden]) button:not([hidden])');
    if (undo && zone === 'page' && pane().scrollTop + pane().clientHeight >= pane().scrollHeight - 2) focus(undo);
    else scroll(direction);
  }
}

function open(page) {
  entering = page;
  go(page);
}

function choose() {
  const at = current();
  if (!at) { focus(start(openDialog() ? 'dialog' : 'page')); return; }
  focus(at, true); // remembered: the choice may draw the page anew
  if (at.matches('.rail__item')) { open(at.dataset.page); return; }
  at.click();
  // a section of Settings: on from its first control
  const card = at.dataset.section && document.getElementById(`settings-${at.dataset.section}`)?.nextElementSibling;
  const first = card && [...card.querySelectorAll(FOCUSABLE)].find(shown);
  if (first) {
    first.focus({ preventScroll: true });
    last = { zone: 'page', page: state.page, name: nameOf(first), rect: first.getBoundingClientRect() };
  }
}

function back() {
  const dialog = openDialog();
  if (dialog) dialog.dispatchEvent(new Event('cancel', { cancelable: true })); // as Escape does; an update that runs refuses it
  else if (document.activeElement?.closest('.rail')) { if (state.page !== 'play') open('play'); }
  else focus(start('rail'));
}

function turn(step) {
  if (openDialog()) return;
  const pages = controls('rail').filter((element) => element.matches('.rail__item')).map((element) => element.dataset.page);
  open(pages[(pages.indexOf(state.page) + step + pages.length) % pages.length]);
}

function act(action) {
  setUsed(true);
  if (DIRECTIONS.includes(action)) move(action);
  else if (action === 'choose') choose();
  else if (action === 'back') back();
  else turn(action === 'next' ? 1 : -1);
}

// ---- Looking at the pad -------------------------------------------------------------------------------------------

function look() {
  const pad = firstPad();
  if (!pad || !document.hasFocus() || document.hidden) {
    clearInterval(timer);
    timer = 0;
    stale = null;
    return;
  }
  const down = new Set([...padElements(pad)].map((element) => ACTIONS[element]).filter(Boolean)), waiting = waitingFor();
  const closed = state.running || waiting === 'pad';
  if (closed || wasClosed || !stale) { // one look longer: the button that just became the new binding is still down
    wasClosed = closed;
    stale = new Set(down);
    before = down;
    repeating = '';
    return;
  }
  for (const action of stale) if (!down.has(action)) stale.delete(action);
  if (entering && state.page === entering && location.hash === `#${entering}`) {
    entering = '';
    focus(start('page'));
  } else if (used && document.activeElement === document.body && last) focus(current()); // the page was drawn anew
  const now = performance.now();
  for (const action of down) {
    // the box that waits for a key: only the way out, for a player without a keyboard
    if (before.has(action) || stale.has(action) || (waiting === 'keyboard' && action !== 'back')) continue;
    if (DIRECTIONS.includes(action)) { repeating = action; repeatAt = now + FIRST_REPEAT; }
    act(action);
  }
  if (repeating && !down.has(repeating)) repeating = '';
  if (repeating && now >= repeatAt && !waiting) { repeatAt = now + REPEAT; act(repeating); }
  before = down;
}

function wake() {
  if (!timer && firstPad()) timer = setInterval(look, 16);
}

// The help line of "The Abyss": the buttons of the pad when it was used last, else null (the keys).
export function padHelp() {
  if (!used) return null;
  const family = padFamily(firstPad()), name = (element) => padLabel(element, family);
  return [[[name('FaceSouth')], 'Choose'], [[name('FaceEast')], 'Back'], [[name('LeftShoulder'), name('RightShoulder')], 'Page']];
}

export function startPad() {
  on('pad', ({ pad }) => { setHostPad(pad ?? null); wake(); }); // Linux: the web view has no pad of its own (launcher/linux/pad.h)
  window.addEventListener('gamepadconnected', wake);
  window.addEventListener('focus', wake);
  document.addEventListener('visibilitychange', wake);
  document.addEventListener('focusin', ({ target }) => { if (used) target.classList.add('pad-focus'); });
  document.addEventListener('focusout', ({ target }) => target.classList.remove('pad-focus'));
  for (const type of ['keydown', 'pointerdown', 'wheel']) window.addEventListener(type, () => setUsed(false), { capture: true, passive: true });
  wake();
}
