// Small DOM helpers: element building, icons, the snackbar, dialogs, and number and date formats.

// h('button', {class: 'button', onclick: fn}, 'Text', child): attributes starting with "on" become listeners;
// text goes in as text, never as HTML.
// What the page calls the game and its folders: toa.exe and backslashes on Windows, toa and slashes on macOS and
// Linux (init.platform from the host; Windows sends none). pcsx2: whether PCSX2 GS exists there (the Renderer row).
// backgroundBake: the bake can go on after the launcher closes (Windows; the others bake while the launcher is open).
// esrgan: the AI texture network (not on macOS or Linux: no AI choice there). platform: 'windows', 'linux' or 'macos'.
export const host = { game: 'toa.exe', sep: '\\', webview: 'WebView2 ', art: 'https://art.toa-launcher.example/', pcsx2: true, backgroundBake: true, esrgan: true, platform: 'windows' };
export function setHost(platform) {
  if (platform === 'macos' || platform === 'linux') host.platform = platform;
  if (platform === 'macos' || platform === 'linux') Object.assign(host, { game: 'toa', sep: '/', webview: '', art: 'toa-app://art/', pcsx2: false, backgroundBake: false, esrgan: false });
  else if (platform) host.backgroundBake = false;
}

export function h(tag, attributes = {}, ...children) {
  const element = document.createElement(tag);
  for (const [name, value] of Object.entries(attributes ?? {})) {
    if (value === false || value === null || value === undefined) continue;
    if (name.startsWith('on') && typeof value === 'function') element.addEventListener(name.slice(2), value);
    else if (name === 'dataset') Object.assign(element.dataset, value);
    else if (value === true) element.setAttribute(name, '');
    else element.setAttribute(name, String(value));
  }
  append(element, children);
  return element;
}

function append(element, children) {
  for (const child of children.flat(Infinity)) {
    if (child === null || child === undefined || child === false) continue;
    element.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
}

const SVG = 'http://www.w3.org/2000/svg';
export function icon(name, extra = '') {
  const svg = document.createElementNS(SVG, 'svg');
  svg.setAttribute('class', `icon ${extra}`.trim());
  svg.setAttribute('aria-hidden', 'true');
  const use = document.createElementNS(SVG, 'use');
  use.setAttribute('href', `icons.svg#${name}`);
  svg.append(use);
  return svg;
}

export function clear(element) {
  element.replaceChildren();
  return element;
}

// ---- Snackbar ----------------------------------------------------------------------------------------------

let snackbarTimer = 0;
export function snackbar(text, action = null, duration = 5000) {
  const bar = document.getElementById('snackbar');
  const button = bar.querySelector('.snackbar__action');
  bar.querySelector('.snackbar__text').textContent = text;
  button.hidden = !action;
  button.onclick = null;
  if (action) {
    button.textContent = action.label;
    button.onclick = () => {
      bar.hidden = true;
      action.run();
    };
  }
  bar.hidden = false;
  bar.style.animation = 'none';
  void bar.offsetWidth; // restart the entrance
  bar.style.animation = '';
  clearTimeout(snackbarTimer);
  snackbarTimer = setTimeout(() => { bar.hidden = true; }, action ? Math.max(duration, 8000) : duration);
}

// ---- Dialogs -----------------------------------------------------------------------------------------------

// dialog({title, body, icon, actions: [{label, value, kind}], onOpen}) resolves with the chosen action's value
// (undefined when dismissed with Escape).
export function dialog({ title, body, iconName, actions, onOpen, dismissValue }) {
  const element = document.getElementById('dialog');
  return new Promise((resolve) => {
    let done = false;
    const finish = (value) => {
      if (done) return;
      done = true;
      element.close();
      resolve(value);
    };
    const kinds = { filled: 'button--filled', danger: 'button--danger' };
    const parts = [
      iconName ? icon(iconName, 'dialog__icon') : null,
      h('h2', { class: 'dialog__title', id: 'dialog-title' }, title),
      h('div', { class: 'dialog__body' }, body),
      h('div', { class: 'dialog__actions' }, actions.map((action) =>
        h('button', {
          class: `button ${kinds[action.kind] ?? 'button--text'}`,
          type: 'button',
          autofocus: action.autofocus,
          onclick: () => finish(action.value),
        }, action.label))),
    ].filter(Boolean);
    clear(element).append(...parts);
    element.setAttribute('aria-labelledby', 'dialog-title');
    element.oncancel = (event) => {
      event.preventDefault();
      finish(dismissValue);
    };
    element.showModal();
    onOpen?.(element, finish);
  });
}

export function paragraphs(...lines) {
  return lines.filter(Boolean).map((line) => h('p', {}, line));
}

// ---- Formats -----------------------------------------------------------------------------------------------

export function bytes(count) {
  const value = Number(count) || 0;
  if (value < 1024) return `${value} B`;
  const units = ['KB', 'MB', 'GB', 'TB'];
  let amount = value / 1024;
  let unit = 0;
  while (amount >= 1024 && unit < units.length - 1) {
    amount /= 1024;
    unit += 1;
  }
  return `${amount.toLocaleString(undefined, { maximumFractionDigits: amount < 10 ? 1 : 0 })} ${units[unit]}`;
}

const dateFormat = new Intl.DateTimeFormat(undefined, { dateStyle: 'medium', timeStyle: 'short' });
export function when(milliseconds) {
  return milliseconds ? dateFormat.format(new Date(milliseconds)) : '';
}

export function duration(seconds) {
  const total = Math.max(0, Math.round(Number(seconds) || 0));
  const hours = Math.floor(total / 3600);
  const minutes = Math.floor((total % 3600) / 60);
  if (hours) return `${hours} h ${minutes} min`;
  if (minutes) return `${minutes} min`;
  return `${total} s`;
}

export function plural(count, one, many = `${one}s`) {
  return `${count.toLocaleString()} ${count === 1 ? one : many}`;
}
