// Messages between the page and toa_launcher.exe (launcher.cpp): call() sends {id, cmd, args} and resolves with the
// reply's result (or rejects with its error); on() listens to the events the launcher sends unasked.

const webview = window.chrome?.webview;
const pending = new Map();
const listeners = new Map();
let nextId = 1;

export const inLauncher = Boolean(webview);

// timeout: milliseconds, or 0 for commands that wait on the player (file dialogs) or on the disk (backups).
export function call(cmd, args = {}, timeout = 15000) {
  return new Promise((resolve, reject) => {
    if (!webview) {
      reject(new Error('This page runs inside toa_launcher.exe.'));
      return;
    }
    const id = nextId++;
    const timer = timeout ? setTimeout(() => {
      pending.delete(id);
      reject(new Error('The launcher did not answer.'));
    }, timeout) : 0;
    pending.set(id, { resolve, reject, timer });
    webview.postMessage(JSON.stringify({ id, cmd, args }));
  });
}

export function on(event, handler) {
  if (!listeners.has(event)) listeners.set(event, new Set());
  listeners.get(event).add(handler);
}

webview?.addEventListener('message', ({ data }) => {
  if (!data || typeof data !== 'object') return;
  if (typeof data.id === 'number' && pending.has(data.id)) {
    const { resolve, reject, timer } = pending.get(data.id);
    pending.delete(data.id);
    clearTimeout(timer);
    if (data.ok) resolve(data.result);
    else reject(new Error(data.error || 'The launcher reported an error.'));
    return;
  }
  if (typeof data.event === 'string') {
    for (const handler of listeners.get(data.event) ?? []) {
      try {
        handler(data.data ?? {});
      } catch (error) {
        console.error(error);
      }
    }
  }
});
