// Patch notes (the Tools page's "What's new", and once after an update), read from CHANGELOG.md so the two never
// drift: the build and the release package copy it into launcher-ui\. Each "## <version> - <date>" section is one
// entry, newest first; "## Unreleased" is left out. Without the file the dialog names only the version.
import { h, dialog } from './ui.js';

const SEEN_KEY = 'toa.notesSeen';
const MAX_BYTES = 512 * 1024;

// Compares "1.2.3" style versions numerically (a suffix after - or + is ignored).
function compareVersions(a, b) {
  const parts = (v) => String(v).split(/[-+]/)[0].split('.').map((n) => Number.parseInt(n, 10) || 0);
  const pa = parts(a);
  const pb = parts(b);
  for (let i = 0; i < Math.max(pa.length, pb.length); i += 1) {
    const d = (pa[i] ?? 0) - (pb[i] ?? 0);
    if (d) return Math.sign(d);
  }
  return 0;
}

// "## 0.1.0 - 2026-11-29" -> { version, date, blocks: [{ list: bool, text }] }; bullets and paragraphs keep their
// wrapped lines joined.
export function parseChangelog(text) {
  const entries = [];
  let entry = null;
  let block = null;
  for (const raw of text.split(/\r?\n/)) {
    const line = raw.trimEnd();
    const head = /^##\s+v?(\d+\.\d+\.\d+[^\s]*)\s*(?:[-–]\s*(.*))?$/.exec(line);
    if (head) {
      entry = { version: head[1], date: (head[2] ?? '').trim(), blocks: [] };
      entries.push(entry);
      block = null;
      continue;
    }
    if (/^#{1,2}\s/.test(line)) {
      entry = null; // "# Changelog", "## Unreleased" and the like
      continue;
    }
    if (!entry) continue;
    if (!line.trim()) {
      block = null;
      continue;
    }
    const bullet = /^\s*[-*]\s+(.*)$/.exec(line);
    if (bullet) {
      block = { list: true, text: bullet[1] };
      entry.blocks.push(block);
    } else if (/^#{3,}\s+/.test(line)) {
      block = { list: false, heading: true, text: line.replace(/^#+\s+/, '') };
      entry.blocks.push(block);
      block = null;
    } else if (block) {
      block.text += ` ${line.trim()}`;
    } else {
      block = { list: false, text: line.trim() };
      entry.blocks.push(block);
    }
  }
  return entries;
}

// Inline markdown as plain text: `code` stays code, links keep their text, ** and _ marks go.
function inline(text) {
  return text.split(/(`[^`]*`)/).map((part) => (part.startsWith('`') && part.endsWith('`') && part.length > 1
    ? h('code', {}, part.slice(1, -1))
    : part.replace(/\[([^\]]*)\]\([^)]*\)/g, '$1').replace(/\*\*|__/g, '')));
}

async function loadEntries() {
  try {
    const response = await fetch('CHANGELOG.md', { cache: 'no-store' });
    if (!response.ok) return null;
    const text = await response.text();
    return parseChangelog(text.length > MAX_BYTES ? text.slice(0, MAX_BYTES) : text);
  } catch {
    return null;
  }
}

export function renderEntry(entry) {
  const parts = [];
  let list = null;
  for (const block of entry.blocks) {
    if (block.list) {
      if (!list) {
        list = h('ul', { class: 'notes__list' });
        parts.push(list);
      }
      list.append(h('li', {}, inline(block.text)));
    } else {
      list = null;
      parts.push(h(block.heading ? 'h4' : 'p', { class: block.heading ? 'notes__heading' : 'notes__text' }, inline(block.text)));
    }
  }
  return h('section', { class: 'notes__entry' },
    h('h3', { class: 'notes__version' }, h('span', { class: 'serial' }, entry.version), entry.date || null),
    parts);
}

// All versions, or with `since` only those after it (up to `upTo`). `current` is named when CHANGELOG.md is missing.
export async function showNotes({ since = null, upTo = null, current = '' } = {}) {
  const all = await loadEntries();
  let entries = (all ?? []).filter((n) => (!since || compareVersions(n.version, since) > 0)
    && (!upTo || compareVersions(n.version, upTo) <= 0));
  if (!entries.length) {
    if (since) return null;
    entries = current ? [{ version: current, date: '', blocks: [] }] : [];
  }
  return dialog({
    title: 'What\'s new',
    iconName: 'history',
    body: h('div', { class: 'notes' }, entries.map(renderEntry)),
    actions: [{ label: 'Close', value: true, kind: 'filled', autofocus: true }],
    dismissValue: true,
  });
}

// Once per update: a fresh install only records its version; a newer launcher than the last one seen shows the
// CHANGELOG.md sections in between. Without browser storage (private profile, blocked) nothing is shown.
export function notesAfterUpdate(version) {
  let seen = null;
  try {
    seen = localStorage.getItem(SEEN_KEY);
    localStorage.setItem(SEEN_KEY, version);
  } catch {
    return;
  }
  if (seen && compareVersions(version, seen) > 0) showNotes({ since: seen, upTo: version });
}
