// The launcher's themes. "light" and "dark" are colour schemes of css/tokens.css; "abyss" and "score" are looks of their own on top of
// one of them (css/abyss.css, css/score.css), with two parts the other themes do not have: the help line and the round score.
import { h } from './ui.js';

export const THEMES = [['system', 'System'], ['light', 'Light'], ['dark', 'Dark'], ['abyss', 'The Abyss'], ['score', 'Yulia\'s Score']];
const LOOKS = { abyss: 'light', score: 'dark' };

export function setLook(theme, systemDark) {
  const root = document.documentElement;
  root.dataset.theme = LOOKS[theme] ?? (theme === 'dark' || (theme !== 'light' && systemDark) ? 'dark' : 'light');
  if (LOOKS[theme]) root.dataset.look = theme;
  else delete root.dataset.look;
}

export const look = () => document.documentElement.dataset.look ?? '';

// The Abyss: the line at the foot, as the game's own menu has it: the keys (or the pad's buttons, pad.js) on the left,
// what the open page is for on the right.
export function helpLine(text, pad) {
  const line = document.getElementById('help-line');
  line.hidden = look() !== 'abyss';
  if (line.hidden) return;
  const keys = pad ?? [[['Tab'], 'Next'], [['Enter'], 'Choose'], [['Space'], 'Switch']];
  line.replaceChildren(...keys.map(([names, what]) => h('span', { class: 'help-line__key' }, names.map((name) => h('kbd', {}, name)), what)),
    h('span', { class: 'help-line__text' }, text));
}

// Yulia's Score: the disc drawn as a round score. Seven rings, one per fonon (the first is the innermost), and one spoke per letter
// of the disc's serial; a note stands on ring n where bit n of the letter's 7-bit code is set. So each release has its own notes.
const SVG = 'http://www.w3.org/2000/svg';
const RING = (ring) => 42 + ring * 21;
export function roundScore(serial) {
  const draw = (tag, attributes) => {
    const element = document.createElementNS(SVG, tag);
    for (const [name, value] of Object.entries(attributes)) element.setAttribute(name, value);
    return element;
  };
  const score = draw('svg', { viewBox: '-200 -200 400 400', class: 'score' });
  score.append(draw('circle', { r: RING(7), class: 'score__plate' }));
  for (let ring = 1; ring <= 7; ring++) score.append(draw('circle', { r: RING(ring), class: `score__ring score__ring--${ring}` }));
  score.append(draw('circle', { r: 14, class: 'score__hole' }));
  if (!serial) return score;
  score.append(draw('path', { d: `M-5 ${-RING(1)}V${-RING(7)}M4 ${-RING(1)}V${-RING(7)}`, class: 'score__bar' }));
  [...serial].forEach((letter, index) => {
    const angle = ((index + 0.5) / serial.length) * 360;
    for (let ring = 1; ring <= 7; ring++) {
      if (!((letter.charCodeAt(0) >> (ring - 1)) & 1)) continue;
      score.append(draw('ellipse', { rx: 8.6, ry: 6, class: 'score__note', transform: `rotate(${angle}) translate(0 ${-RING(ring)}) rotate(-20)` }));
    }
  });
  return score;
}
