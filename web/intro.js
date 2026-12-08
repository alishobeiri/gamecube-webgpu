// SPDX-License-Identifier: GPL-2.0-or-later
// Intro scene: a 3D console drawn with CSS transforms. Pick a disc, it drops into the console,
// press the power button, and the game boots full screen. The regular page sits underneath.
const $ = (id) => document.getElementById(id);
const intro = $('intro');
const shelf = $('shelf'), hint = $('hint');
let chosen = null;      // { file: Blob | null, name, url?, handle? }
let busy = false;

// ---- the 3D console ----
import { createConsole } from './console3d.js';
import { coverFor } from './covers.js';
import { unlockAudio } from '../audio/audio.js';
const gc = createConsole($('scene'), { onPower: powerOn, onConsole: () => explain(), tag: $('powertag') }).catch((e) => { console.error(e); return null; });

// ---- remembered discs (file handles kept in IndexedDB; Chrome and Edge only) ----
const db = new Promise((res) => {
  try {
    const r = indexedDB.open('gcw-discs', 1);
    r.onupgradeneeded = () => r.result.createObjectStore('discs', { keyPath: 'name' });
    r.onsuccess = () => res(r.result); r.onerror = () => res(null);
  } catch { res(null); }
});
const tx = async (mode, fn) => {
  const d = await db; if (!d) return null;
  return new Promise((res) => { const t = d.transaction('discs', mode); const q = fn(t.objectStore('discs')); t.oncomplete = () => res(q?.result); t.onerror = () => res(null); });
};
const remember = (name, handle) => tx('readwrite', (s) => s.put({ name, handle, time: Date.now() }));
const forget = (name) => tx('readwrite', (s) => s.delete(name));
const remembered = async () => ((await tx('readonly', (s) => s.getAll())) || []).sort((a, b) => b.time - a.time);

// a disc's colours come from its name, so each game keeps its own look
const hue = (name) => { let h = 0; for (const c of name) h = (h * 31 + c.charCodeAt(0)) >>> 0; return h % 360; };
const pretty = (name) => name.replace(/\.(iso|gcm|rvz|gcz|ciso|wia|dol|elf)$/i, '').replace(/\.nkit$/i, '').replace(/[_]+/g, ' ').replace(/\s*\((USA|Europe|Japan|En,[^)]*)\)/gi, '').trim();

// ---- the disc carousel: one sleeve in the middle (its disc slides out), neighbours shrink away ----
const BUILTIN = [
  { name: 'Blockamok Remix.dol', cover: 'blockamok', sub: '3D block dodging · MIT', url: 'games/blockamok/blockamok.dol', tips: 'Blockamok: Enter (Start) to fly, arrows to steer, D (Z) for options.' },
  { name: 'Crafti.dol', cover: 'crafti', sub: '3D block building · GPL', url: 'games/crafti/crafti.dol', tips: 'Crafti: arrows walk, IJKL look (C-stick), S = jump (X), X = place block (A), Z = remove block (B), Enter = block list, D = save and quit (Z).' },
  { name: 'Super Methane Brothers.dol', cover: 'methane', sub: 'Arcade platformer · GPL · 1–2 players', url: 'games/methane/methane.dol', tips: 'Super Methane Brothers: X (A) starts and fires gas — hold to suck in a trapped baddie, release to throw it. Arrows move, Enter pauses.' },
  { name: 'Test scene.dol', cover: 'test', sub: 'Built-in homebrew demo', url: 'testrom/gxtest.dol' },
];
const carousel = $('carousel'), meta = $('meta'), dots = $('dots');
let items = [], els = [], active = 0, dragged = false;

function makeItem(it, i) {
  const b = document.createElement('button'); b.type = 'button'; b.className = 'item';
  b.setAttribute('aria-label', pretty(it.name));
  b.innerHTML = '<span class="disc"><img alt="" draggable="false"></span><span class="sleeve"><img alt="" draggable="false"></span>';
  const art = coverFor(it.cover, it.name, pretty(it.name));
  for (const im of b.querySelectorAll('img')) im.src = art;
  b.addEventListener('click', (e) => { if (!dragged) activate(i, e); });
  if (it.handle) {
    const x = document.createElement('span'); x.className = 'x'; x.textContent = '×'; x.title = 'Forget this disc';
    x.addEventListener('click', async (e) => { e.stopPropagation(); await forget(it.name); fillShelf(); });
    b.appendChild(x);
  }
  return b;
}
async function fillShelf(focus) {
  const keep = focus ?? items[active]?.name;
  const saved = (await remembered()).map((d) => ({ name: d.name, sub: 'Played before · from your computer', handle: d }));
  items = [...saved, ...BUILTIN.filter((b) => !saved.some((s) => s.name === b.name))];
  shelf.textContent = ''; dots.textContent = '';
  els = items.map((it, i) => shelf.appendChild(makeItem(it, i)));
  items.forEach((it, i) => {
    const d = document.createElement('button'); d.type = 'button'; d.setAttribute('aria-label', pretty(it.name));
    d.addEventListener('click', () => go(i)); dots.appendChild(d);
  });
  const k = items.findIndex((it) => it.name === keep);
  active = Math.max(0, k);
  layout();
}
// place every sleeve from the middle outward; the middle one makes room for its disc on the right
function layout() {
  // labels first: reading offsetWidth below flushes styles, which would otherwise animate the first paint
  [...dots.children].forEach((d, i) => d.setAttribute('aria-current', i === active));
  const it = items[active];
  if (it) { meta.querySelector('.t').textContent = pretty(it.name); meta.querySelector('.s').textContent = it.sub || ''; }
  const cs = els[0]?.offsetWidth || 160, gap = cs * 0.1, out = cs * 0.34;
  const scale = (o) => 1 - Math.min(Math.abs(o), 3) * 0.17;
  const x = new Map([[active, -out / 2]]);
  for (let i = active + 1, edge = out / 2 + cs / 2; i < items.length; i++) { const w = cs * scale(i - active); x.set(i, edge + gap + w / 2); edge += gap + w; }
  for (let i = active - 1, edge = -out / 2 - cs / 2; i >= 0; i--) { const w = cs * scale(i - active); x.set(i, edge - gap - w / 2); edge -= gap + w; }
  els.forEach((el, i) => {
    const o = i - active, far = Math.abs(o) > 3;
    el.style.transform = `translateX(${x.get(i)}px) scale(${scale(o)})`;
    el.style.opacity = far ? 0 : [1, 0.6, 0.32, 0.14][Math.abs(o)];
    el.style.zIndex = 10 - Math.abs(o);
    el.style.visibility = far ? 'hidden' : '';
    el.classList.toggle('active', o === 0);
    el.classList.toggle('in', !!chosen && chosen.name === items[i].name);
    el.tabIndex = o === 0 ? 0 : -1;
  });
}
function go(i) {
  i = Math.max(0, Math.min(items.length - 1, i));
  if (i === active) return;
  active = i; layout(); click(1400);
}
// a side sleeve comes to the middle; the middle one goes into the console (or, once in, powers on)
function activate(i, event) {
  if (i !== active) return go(i);
  const it = items[i];
  if (chosen?.name === it.name && intro.classList.contains('loaded')) return powerOn(event);
  if (it.handle) pickHandle(it.handle); else insert(it);
}
$('addgame').addEventListener('click', openFile);
addEventListener('keydown', (e) => {
  if (intro.hidden || !$('help').hidden || e.target.closest?.('input, select, textarea')) return;
  if (e.key === 'ArrowLeft' || e.key === 'ArrowRight') { e.preventDefault(); go(active + (e.key === 'ArrowLeft' ? -1 : 1)); els[active]?.focus({ preventScroll: true }); }
  else if (e.key === 'Enter' && !e.target.closest?.('button, a, label')) { e.preventDefault(); activate(active, e); }
});
// trackpad / wheel: one sleeve per notch, horizontal or vertical
let wheelAcc = 0, wheelAt = 0;
carousel.addEventListener('wheel', (e) => {
  e.preventDefault();
  wheelAcc += Math.abs(e.deltaX) > Math.abs(e.deltaY) ? e.deltaX : e.deltaY;
  if (Math.abs(wheelAcc) > 40 && performance.now() > wheelAt) { go(active + Math.sign(wheelAcc)); wheelAcc = 0; wheelAt = performance.now() + 160; }
}, { passive: false });
// drag / swipe: steps one sleeve each time the pointer travels half a sleeve
let dragX = null;
carousel.addEventListener('pointerdown', (e) => { dragX = e.clientX; dragged = false; });
addEventListener('pointermove', (e) => {
  if (dragX === null) return;
  const dx = e.clientX - dragX, step = (els[0]?.offsetWidth || 160) * 0.5;
  if (Math.abs(dx) > 8) dragged = true;
  if (Math.abs(dx) > step) { go(active - Math.sign(dx)); dragX = e.clientX; }
});
addEventListener('pointerup', () => { dragX = null; setTimeout(() => { dragged = false; }); });
addEventListener('resize', layout);
async function openFile() {
  if (window.showOpenFilePicker) {
    try {
      const [h] = await showOpenFilePicker({ types: [{ description: 'GameCube discs and programs', accept: { 'application/octet-stream': ['.iso', '.gcm', '.rvz', '.gcz', '.ciso', '.wia', '.dol', '.elf'] } }] });
      const file = await h.getFile();
      remember(file.name, h).then(() => fillShelf(file.name));
      insert({ file, name: file.name });
    } catch (e) { if (e.name !== 'AbortError') $('file').click(); }
  } else $('file').click();
}
async function pickHandle(d) {
  try {
    if ((await d.handle.queryPermission({ mode: 'read' })) !== 'granted' && (await d.handle.requestPermission({ mode: 'read' })) !== 'granted') return;
    const file = await d.handle.getFile();
    remember(d.name, d.handle);
    insert({ file, name: file.name });
  } catch { say('That file has moved or was deleted. Open it again.'); forget(d.name).then(fillShelf); }
}
// the header's file input also works while the intro is showing
$('file').addEventListener('change', (e) => { const f = e.target.files[0]; if (f && !intro.hidden) { e.stopImmediatePropagation(); insert({ file: f, name: f.name }); e.target.value = ''; } }, true);
intro.addEventListener('dragover', (e) => { e.preventDefault(); e.stopPropagation(); intro.classList.add('drag'); });
intro.addEventListener('dragleave', (e) => { e.stopPropagation(); intro.classList.remove('drag'); });
intro.addEventListener('drop', async (e) => {
  e.preventDefault(); e.stopPropagation(); intro.classList.remove('drag');
  const item = e.dataTransfer.items?.[0];
  const h = item?.getAsFileSystemHandle ? await item.getAsFileSystemHandle().catch(() => null) : null;
  const f = e.dataTransfer.files[0] || (h && await h.getFile());
  if (!f) return;
  if (h && h.kind === 'file') remember(f.name, h).then(() => fillShelf(f.name));
  insert({ file: f, name: f.name });
});

// once a disc is in, the status line is a power button too
hint.addEventListener('click', (e) => { if (chosen && intro.classList.contains('loaded')) powerOn(e); });
$('powertag').addEventListener('click', powerOn);
// A visitor who clicks the lid or the tray expects it to open: say what to do instead.
function explain() {
  if (busy) return;
  if (!chosen) { say('Tap a disc below to put it in'); flashShelf(); }
  else say('Press power to start');
}
function flashShelf() { shelf.classList.remove('flash'); void shelf.offsetWidth; shelf.classList.add('flash'); carousel.scrollIntoView({ block: 'nearest', behavior: 'smooth' }); }
function say(t) { hint.textContent = t; hint.classList.remove('pop'); void hint.offsetWidth; hint.classList.add('pop'); }

// ---- the disc goes in ----
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
async function insert(d) {
  if (busy) return;
  intro.classList.add('busy');
  intro.scrollTo({ top: 0, behavior: 'smooth' });   // back up to the console to watch the disc go in
  busy = true;
  chosen = d;
  window.gcwGameLabel = d.url ? pretty(d.name) : 'own game';   // never a visitor's own file name
  layout();   // its sleeve shows empty: the disc is in the console
  intro.classList.remove('on', 'loaded');
  const c = await gc;
  let seen = false; try { seen = localStorage.getItem('gcw-played') === '1'; } catch { /* ignore */ }
  if (c) await c.insert(d.name, hue(d.name), seen);   // the disc animation only the first time
  window.gcwTrack?.('disc_selected', { game: window.gcwGameLabel, first_time: !seen });
  intro.classList.add('loaded'); intro.classList.remove('busy');
  say('Press power to start');
  busy = false;
  if (powerQueued) { powerQueued = false; powerOn(); }
}

// ---- power on ----
let powerQueued = false;   // power pressed while the disc was still going in: start once it is in
async function powerOn(event) {
  if (busy) {
    if (chosen && !intro.classList.contains('on')) {
      unlockAudio(event); // boot waits for disc animation, user activation does not
      powerQueued = true;
      say('Starting…');
    }
    return;
  }
  if (!chosen) { say('Choose a disc first'); flashShelf(); return; }
  busy = true;
  // Unlock audio before fullscreen can consume activation; don't await either.
  unlockAudio(event);
  const fs = $('fsopt').checked ? enterFullscreen() : null;
  intro.classList.add('on');
  chime();
  const c = await gc; c?.powerOn();
  const file = chosen.file || await (await fetch(chosen.url)).blob();
  // on phones, free the 3D scene before the emulator takes its memory; computers boot right away
  const phone = matchMedia('(pointer:coarse)').matches;
  if (!phone) window.gcw.load(file, chosen.name);
  await wait(800);
  document.body.classList.add('playing');  // the game view grows out of the console as it fades
  intro.classList.add('zoom'); c?.zoomIn(1000);
  showUi();
  await wait(1000);
  intro.hidden = true; c?.stop();
  if (phone) window.gcw.load(file, chosen.name);
  try { localStorage.setItem('gcw-played', '1'); } catch { /* ignore */ }
  window.gcwTrack?.('power_on', { game: window.gcwGameLabel });
  $('gametips').textContent = chosen.tips || ''; $('gametips').hidden = !chosen.tips;
  if (chosen.tips) setTimeout(() => window.gcwNotice?.(chosen.tips), 600);
  if (helpAuto() && !matchMedia('(pointer:coarse)').matches) setTimeout(openHelp, 1400);   // keyboard help; phones get the touch pad
  await fs;
}
// in the play view the toolbar shows while the mouse moves, then fades away
let uiTimer;
function showUi() { document.body.classList.add('ui'); clearTimeout(uiTimer); uiTimer = setTimeout(() => document.body.classList.remove('ui'), 2500); }
addEventListener('pointermove', () => { if (document.body.classList.contains('playing')) showUi(); });
// ---- controller photo: every button and direction gets its key, joined by a line; keys light up when pressed ----
const padCallouts = new Map();   // keyboard code -> callout group
{
  const NS = 'http://www.w3.org/2000/svg';
  const OX = 200, OY = 48;         // where the photo sits in the drawing
  const C = [  // photo x,y · label column ('l'/'r'/'t') and y (or x for 't') · key · code · name
    [255, 70, 'l', 70, 'Q', 'KeyQ', 'L trigger'],
    [322, 58, 'l', 140, '↑', 'ArrowUp', 'Stick up'],
    [280, 100, 'l', 190, '←', 'ArrowLeft', 'Stick left'],
    [364, 96, 'l', 240, '→', 'ArrowRight', 'Stick right'],
    [322, 138, 'l', 290, '↓', 'ArrowDown', 'Stick down'],
    [325, 268, 'l', 380, 'T', 'KeyT', 'D-pad up'],
    [285, 306, 'l', 430, 'F', 'KeyF', 'D-pad left'],
    [360, 298, 'l', 480, 'H', 'KeyH', 'D-pad right'],
    [318, 336, 'l', 530, 'G', 'KeyG', 'D-pad down'],
    [562, 228, 't', 620, 'Enter', 'Enter', 'Start / pause'],
    [880, 175, 'r', 70, 'W', 'KeyW', 'R trigger'],
    [945, 215, 'r', 130, 'D', 'KeyD', 'Z'],
    [802, 195, 'r', 190, 'A', 'KeyA', 'Y'],
    [865, 298, 'r', 250, 'S', 'KeyS', 'X'],
    [770, 278, 'r', 310, 'X', 'KeyX', 'A'],
    [662, 287, 'r', 370, 'Z', 'KeyZ', 'B'],
    [565, 358, 'r', 470, 'I', 'KeyI', 'C-stick up'],
    [528, 396, 'r', 520, 'J', 'KeyJ', 'C-stick left'],
    [598, 386, 'r', 570, 'L', 'KeyL', 'C-stick right'],
    [558, 418, 'r', 620, 'K', 'KeyK', 'C-stick down'],
  ];
  const root = $('callouts');
  const el = (t, a, parent) => { const e = document.createElementNS(NS, t); for (const k in a) e.setAttribute(k, a[k]); parent.appendChild(e); return e; };
  for (const [px, py, side, pos, key, code, name] of C) {
    const tx = OX + px, ty = OY + py;
    const g = el('g', { class: 'c' }, root);
    const w = Math.max(40, key.length * 14 + 18);
    let kx, ky, lx, ly, nx, anchor;
    if (side === 'l') { kx = 150 - w; ky = pos; lx = 150; ly = pos; nx = kx - 10; anchor = 'end'; }
    else if (side === 'r') { kx = 1250; ky = pos; lx = 1250; ly = pos; nx = kx + w + 10; anchor = 'start'; }
    else { kx = pos - w / 2; ky = 22; lx = pos; ly = 22 + 18; nx = kx + w + 10; anchor = 'start'; }
    el('circle', { class: 'glow', cx: tx, cy: ty, r: 26 }, g);
    el('path', { class: 'line', d: `M${lx} ${ly} L${tx} ${ty}` }, g);
    el('circle', { class: 'dot', cx: tx, cy: ty, r: 6 }, g);
    const k = el('g', { class: 'key' }, g);
    el('rect', { x: kx, y: ky - 18, width: w, height: 36, rx: 8 }, k);
    el('text', { class: 'kt', x: kx + w / 2, y: ky + 8 }, k).textContent = key;
    el('text', { class: 'name', x: nx, y: ky + 7, 'text-anchor': anchor }, g).textContent = name;
    padCallouts.set(code, g);
  }
}
// ---- controls menu: shown when a game starts (unless turned off), reopened with the button or "?" ----
const help = $('help');
const settings = $('settings-panel');
const helpAuto = () => { try { return localStorage.getItem('gcw-help-auto') !== '0'; } catch { return true; } };
$('helpauto').checked = helpAuto();
$('helpauto').addEventListener('change', (e) => { try { localStorage.setItem('gcw-help-auto', e.target.checked ? '1' : '0'); } catch { /* private mode */ } });
function openHelp() { help.classList.remove('closing'); help.hidden = false; }
function closeHelp() {   // fade and slide away, then hide
  if (help.hidden || help.classList.contains('closing')) return;
  help.classList.add('closing');
  setTimeout(() => { help.hidden = true; help.classList.remove('closing'); }, 450);
}
$('helpbtn').addEventListener('click', openHelp);
$('helpclose').addEventListener('click', closeHelp);
help.addEventListener('click', (e) => { if (e.target === help) closeHelp(); });
addEventListener('keydown', (e) => {
  if (settings.open) return; // Let the native dialog handle Escape and navigation.
  if (!help.hidden && e.key === 'Escape') { e.preventDefault(); closeHelp(); return; }
  if (e.key === 'Escape' && viewportMode) { e.preventDefault(); leaveFullscreen(); return; }
  if (help.hidden && e.code === 'KeyV' && !e.repeat && !e.altKey && !e.ctrlKey && !e.metaKey &&
      !e.target?.closest?.('input, textarea, select, [contenteditable]') && document.body.classList.contains('playing')) {
    e.preventDefault(); e.shiftKey ? toggleGameOnly() : toggleFullscreen(); return;
  }
  if (e.key === '?' && document.body.classList.contains('playing')) { help.hidden ? openHelp() : closeHelp(); return; }
  if (!help.hidden) { padCallouts.get(e.code)?.classList.add('on'); if (e.code === 'Enter') e.preventDefault(); }
}, true);
addEventListener('keyup', (e) => padCallouts.get(e.code)?.classList.remove('on'), true);
addEventListener('blur', () => { for (const g of padCallouts.values()) g.classList.remove('on'); });
$('more').addEventListener('click', () => {
  if (!settings.open) {
    settings.showModal();
    $('more').setAttribute('aria-expanded', 'true');
  }
});
$('settings-close').addEventListener('click', () => settings.close());
settings.addEventListener('click', (event) => {
  if (event.target === settings) settings.close(); // backdrop
});
settings.addEventListener('close', () => {
  if (settings.open) return;
  $('more').setAttribute('aria-expanded', 'false');
  if (!fullscreenPending && !document.body.classList.contains('immersive') && help.hidden)
    $('more').focus({ preventScroll: true });
});
$('settings-controls').addEventListener('click', () => {
  settings.close();
  openHelp();
  $('helpclose').focus({ preventScroll: true });
});

// Presentation only: don't restart the emulator or alter its internal resolution.
const displayRatio = $('display-ratio');
const ratioChoices = displayRatio.querySelectorAll('input[name="aspect-ratio"]');
function setDisplayRatio(value) {
  const ratio = value === '16:9' ? '16:9' : '4:3';
  document.body.dataset.displayRatio = ratio;
  for (const choice of ratioChoices) choice.checked = choice.value === ratio;
  $('display-ratio-hint').hidden = ratio !== '16:9';
}
try { setDisplayRatio(localStorage.getItem('gcw-display-ratio')); } catch { setDisplayRatio('4:3'); }
displayRatio.addEventListener('change', (event) => {
  if (event.target.name !== 'aspect-ratio') return;
  setDisplayRatio(event.target.value);
  try { localStorage.setItem('gcw-display-ratio', event.target.value); } catch { /* private mode */ }
});

// The page, not just the picture, goes fullscreen so the touch overlay,
// toolbar and controls dialog stay in the same fullscreen subtree.
const fullscreenTarget = document.documentElement;
let viewportMode = false, fullscreenPending = false, gameOnlyMode = false;
let touchAvailable = navigator.maxTouchPoints > 0 || matchMedia('(any-pointer:coarse)').matches;
let touchVisible = true;
function syncFullscreenTouch() {
  document.body.classList.toggle('has-touch', touchAvailable);
  document.body.classList.toggle('touch-hidden', !touchVisible);
  $('fullscreen-touch').hidden = !touchAvailable || gameOnlyMode;
  $('fullscreen-touch').setAttribute('aria-pressed', String(touchVisible));
}
addEventListener('pointerdown', (event) => {
  if (event.pointerType !== 'touch' || touchAvailable) return;
  touchAvailable = true;
  syncFullscreenTouch();
}, true);
addEventListener('gcw:physical-input', () => {
  if (!document.body.classList.contains('playing') || !help.hidden || !touchVisible) return;
  touchVisible = false;
  syncFullscreenTouch();
});
$('fullscreen-touch').addEventListener('click', () => {
  touchVisible = !touchVisible;
  syncFullscreenTouch();
});
syncFullscreenTouch();
const isNativeFullscreen = () => document.fullscreenElement === fullscreenTarget;
function syncFullscreen() {
  const active = viewportMode || isNativeFullscreen();
  const wasActive = document.body.classList.contains('immersive');
  const wasGameOnly = document.body.classList.contains('game-only');
  if (!active && !fullscreenPending) gameOnlyMode = false;
  const gameOnly = active && gameOnlyMode;
  document.body.classList.toggle('immersive', active);
  document.body.classList.toggle('game-only', gameOnly);
  $('fullscreen-actions').hidden = !active || gameOnly;
  syncFullscreenTouch();
  if (active && (!wasActive || (gameOnly && !wasGameOnly))) {
    if (settings.open) settings.close();
    $('stage').focus({ preventScroll: true });
  } else if (!active && wasActive) {
    $(wasGameOnly ? 'more' : 'fsbtn').focus({ preventScroll: true });
  }
  $('fsbtn').setAttribute('aria-pressed', String(active));
  $('fsbtn').title = active ? 'Exit fullscreen (V)' : 'Fullscreen (V or double-click the picture)';
}
async function enterFullscreen() {
  if (fullscreenPending || viewportMode || document.fullscreenElement) return;
  fullscreenPending = true;
  try {
    if (document.fullscreenEnabled && fullscreenTarget.requestFullscreen) {
      await fullscreenTarget.requestFullscreen();
    } else {
      viewportMode = true;
    }
  } catch { viewportMode = true; } // fill the page even when the browser keeps its chrome
  finally { fullscreenPending = false; syncFullscreen(); }
}
async function leaveFullscreen() {
  if (fullscreenPending) return;
  fullscreenPending = true;
  viewportMode = false;
  try { if (isNativeFullscreen()) await document.exitFullscreen(); }
  catch { /* fullscreenchange (or current state) remains authoritative */ }
  finally { fullscreenPending = false; syncFullscreen(); }
}
function toggleFullscreen() {
  return viewportMode || isNativeFullscreen() ? leaveFullscreen() : enterFullscreen();
}
document.addEventListener('fullscreenchange', syncFullscreen);
$('fsbtn').addEventListener('click', toggleFullscreen);
$('stage').addEventListener('dblclick', toggleFullscreen);
function toggleGameOnly() {
  if (fullscreenPending) return;
  if (gameOnlyMode) return leaveFullscreen();
  if (document.fullscreenElement && !isNativeFullscreen()) return;
  gameOnlyMode = true;
  if (viewportMode || isNativeFullscreen()) syncFullscreen();
  else return enterFullscreen();
}
$('game-only-btn').addEventListener('click', () => { settings.close(); toggleGameOnly(); });
$('game-only-exit').addEventListener('click', leaveFullscreen);
// Enter belongs to the focused UI buttons, not the game's Start input.
for (const id of ['more', 'fsbtn', 'game-only-btn', 'fullscreen-touch', 'game-only-exit']) {
  const button = $(id);
  button.addEventListener('keydown', (e) => {
    if (e.key !== 'Enter') return;
    e.preventDefault();
    e.stopPropagation();
    if (!e.repeat) button.click();
  });
  button.addEventListener('keyup', (e) => { if (e.key === 'Enter') e.stopPropagation(); });
}

// ---- small sounds, synthesized (nothing copied) ----
let ac;
const audio = () => (ac ||= new AudioContext());
function click(freq) {
  try {
    const a = audio(), o = a.createOscillator(), g = a.createGain();
    o.type = 'square'; o.frequency.value = freq; g.gain.setValueAtTime(0.05, a.currentTime); g.gain.exponentialRampToValueAtTime(0.0001, a.currentTime + 0.08);
    o.connect(g).connect(a.destination); o.start(); o.stop(a.currentTime + 0.09);
  } catch { /* no sound */ }
}
function chime() {
  try {
    const a = audio(), t = a.currentTime;
    [392, 523.25, 659.25, 783.99, 1046.5].forEach((f, i) => {
      const o = a.createOscillator(), g = a.createGain();
      o.type = i % 2 ? 'triangle' : 'sine'; o.frequency.value = f;
      g.gain.setValueAtTime(0, t + i * 0.09); g.gain.linearRampToValueAtTime(0.09, t + i * 0.09 + 0.02); g.gain.exponentialRampToValueAtTime(0.0001, t + i * 0.09 + 1.2);
      o.connect(g).connect(a.destination); o.start(t + i * 0.09); o.stop(t + i * 0.09 + 1.3);
    });
  } catch { /* no sound */ }
}

fillShelf();

// ---- on-screen controller for touch screens (shown in the play view) ----
{
  const tp = document.createElement('div'); tp.id = 'touchpad';
  tp.innerHTML = `
    <div class="tl"><button data-b="L">L</button><button data-b="Z" class="z">Z</button></div>
    <div class="tr"><button data-b="R">R</button></div>
    <div class="stick" data-stick="M"><div class="knob"></div></div>
    <div class="btns"><button data-b="Y" class="y">Y</button><button data-b="X" class="x">X</button><button data-b="A" class="a">A</button><button data-b="B" class="b">B</button></div>
    <button data-b="Start" class="start">Start</button>
    <div class="stick small" data-stick="C"><div class="knob"></div></div>`;
  $('stage').parentElement.appendChild(tp);
  const set = (n, v) => window.gcw?.setTouch(n, v);
  for (const b of tp.querySelectorAll('button[data-b]')) {
    const n = b.dataset.b;
    const up = () => { b.classList.remove('on'); set(n, 0); };
    b.addEventListener('pointerdown', (e) => { e.preventDefault(); b.setPointerCapture(e.pointerId); b.classList.add('on'); set(n, 1); navigator.vibrate?.(8); });
    b.addEventListener('pointerup', up); b.addEventListener('pointercancel', up); b.addEventListener('lostpointercapture', up);
  }
  for (const st of tp.querySelectorAll('.stick')) {   // analog stick: distance from the centre sets how far it is pushed
    const p = st.dataset.stick, knob = st.querySelector('.knob');
    const move = (e) => {
      const r = st.getBoundingClientRect(), R = r.width / 2;
      let dx = (e.clientX - r.left - R) / R, dy = (e.clientY - r.top - R) / R;
      const m = Math.hypot(dx, dy); if (m > 1) { dx /= m; dy /= m; }
      knob.style.transform = `translate(${dx * R * 0.6}px, ${dy * R * 0.6}px)`;
      set(p + 'R', Math.max(0, dx)); set(p + 'L', Math.max(0, -dx)); set(p + 'D', Math.max(0, dy)); set(p + 'U', Math.max(0, -dy));
    };
    const end = () => { knob.style.transform = ''; for (const d of 'RLDU') set(p + d, 0); };
    st.addEventListener('pointerdown', (e) => { e.preventDefault(); st.setPointerCapture(e.pointerId); move(e); });
    st.addEventListener('pointermove', (e) => { if (st.hasPointerCapture(e.pointerId)) move(e); });
    st.addEventListener('pointerup', end); st.addEventListener('pointercancel', end);
    st.addEventListener('lostpointercapture', end);
  }
  // a game controller takes over: hide the touch one
  addEventListener('gamepadconnected', () => document.body.classList.add('haspad'));
}

// No zooming while playing on a phone: Safari ignores user-scalable=no, so stop its pinch and
// double-tap gestures directly.
for (const ev of ['gesturestart', 'gesturechange', 'gestureend']) document.addEventListener(ev, (e) => { if (document.body.classList.contains('playing')) e.preventDefault(); }, { passive: false });
document.addEventListener('touchmove', (e) => { if (document.body.classList.contains('playing') && e.touches.length > 1) e.preventDefault(); }, { passive: false });
let lastTouchEnd = 0;
document.addEventListener('touchend', (e) => {
  const now = Date.now();
  if (settings.open) return;
  if (document.body.classList.contains('playing') && now - lastTouchEnd < 350) e.preventDefault();   // double tap
  lastTouchEnd = now;
}, { passive: false });

// ---- after a crash: the last visit's report was never closed ----
{
  let last = null;
  try { last = JSON.parse(localStorage.getItem('gcw-last') || 'null'); } catch { /* ignore */ }
  if (last && !last.clean && Date.now() - last.time < 30 * 60 * 1000) {
    const safe = new URLSearchParams(location.search).has('safe');
    const box = document.createElement('div'); box.id = 'crashbox';
    box.innerHTML = `<b>The last game stopped unexpectedly</b> (${last.game || 'a game'}, after ${last.stats || 'starting'}).
      <span><button id="crashcopy">📋 Copy report</button><button id="crashsafe">Safe mode: no WebGPU</button><button id="crashsafe2">Safe mode: no translator</button><button id="crashx">Dismiss</button></span>`;
    $('ui').prepend(box);
    const text = Object.entries(last).map(([k, v]) => k + ': ' + v).join('\n');
    window.gcwTrack?.('previous_crash', { game: /\.dol$/i.test(last.game || '') ? pretty(last.game) : 'own game', stats: last.stats, renderer: last.renderer,
      cpu: last.cpu, jitoff: last.jitoff, memory_mib: last.memMiB, jit: last.jit, info: last.info });
    $('crashcopy').onclick = async () => {
      try { await navigator.clipboard.writeText('gc-webgpu crash report\n' + text); $('crashcopy').textContent = '✓ Copied'; }
      catch { const w = open('', '_blank'); if (w) w.document.body.innerText = text; }
    };
    $('crashsafe').onclick = () => { location.search = '?safe'; };          // software renderer
    $('crashsafe2').onclick = () => { location.search = '?cpu=5'; };       // WebGPU, but Dolphin's cached interpreter instead of our translator
    $('crashx').onclick = () => { box.remove(); try { last.clean = true; localStorage.setItem('gcw-last', JSON.stringify(last)); } catch { /* ignore */ } };
  }
}
