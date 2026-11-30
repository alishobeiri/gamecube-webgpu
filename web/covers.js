// SPDX-License-Identifier: GPL-2.0-or-later
// Cover art for the disc carousel, drawn here as SVG (nothing copied). Each bundled game has its
// own; any other disc gets one made from its name. Returned as data: URLs, so the same art can be
// used several times on the page (sleeve, disc face) without SVG ids clashing.
const esc = (s) => String(s).replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);
const url = (body, defs = '') =>
  'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
    `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 300 300"><defs>${defs}</defs>${body}</svg>`);
const FONT = 'font-family="system-ui,-apple-system,Segoe UI,Roboto,sans-serif"';
const text = (t, x, y, size, fill, extra = '') =>
  `<text x="${x}" y="${y}" ${extra.includes('font-family') ? '' : FONT} font-weight="800" font-size="${size}" fill="${fill}" ${extra}>${esc(t)}</text>`;
const pts = (a) => a.map((p) => p.map((v) => v.toFixed(1)).join(',')).join(' ');

// flying through a field of blocks
function blockamok() {
  const vp = [150, 112];
  let g = '';
  for (let k = 0; k < 18; k++) {   // tunnel lines
    const a = (k / 18) * Math.PI * 2;
    g += `<line x1="${vp[0]}" y1="${vp[1]}" x2="${vp[0] + Math.cos(a) * 420}" y2="${vp[1] + Math.sin(a) * 420}" stroke="#5b6cff" stroke-opacity=".18"/>`;
  }
  for (const d of [14, 34, 64, 108, 172]) g += `<rect x="${vp[0] - d}" y="${vp[1] - d * 0.8}" width="${d * 2}" height="${d * 1.6}" fill="none" stroke="#5b6cff" stroke-opacity="${0.1 + d / 900}"/>`;
  const cubes = [   // x, y, size, colour; far ones first
    [170, 98, 10, '#35d6ff'], [128, 120, 12, '#ff4f8b'], [182, 132, 16, '#ff8a3d'], [104, 84, 18, '#35d6ff'],
    [214, 70, 26, '#ff4f8b'], [74, 150, 30, '#ff8a3d'], [236, 168, 40, '#35d6ff'], [30, 50, 44, '#ff4f8b'], [150, 196, 34, '#ff8a3d'],
  ];
  for (const [x, y, s, c] of cubes) {
    const f = [[x - s, y - s], [x + s, y - s], [x + s, y + s], [x - s, y + s]];
    const b = f.map(([px, py]) => [vp[0] + (px - vp[0]) * 0.8, vp[1] + (py - vp[1]) * 0.8]);
    for (let i = 0; i < 4; i++) {
      const j = (i + 1) % 4, q = pts([f[i], f[j], b[j], b[i]]);
      g += `<polygon points="${q}" fill="${c}"/><polygon points="${q}" fill="#000" fill-opacity="${0.25 + i * 0.1}"/>`;
    }
    g += `<polygon points="${pts(f)}" fill="${c}"/><polygon points="${pts(f)}" fill="url(#bh)"/>`;
  }
  return url(
    `<rect width="300" height="300" fill="url(#bg)"/>${g}<rect y="200" width="300" height="100" fill="url(#bf)"/>` +
    text('REMIX', 24, 236, 14, '#ff8a3d', 'letter-spacing="5"') + text('BLOCKAMOK', 22, 272, 38, '#fff', 'letter-spacing="-1"'),
    '<linearGradient id="bg" x2="0" y2="1"><stop offset="0" stop-color="#0a0f33"/><stop offset="1" stop-color="#1e0d3d"/></linearGradient>' +
    '<linearGradient id="bf" x2="0" y2="1"><stop offset="0" stop-color="#0a0820" stop-opacity="0"/><stop offset=".6" stop-color="#0a0820" stop-opacity=".9"/></linearGradient>' +
    '<linearGradient id="bh" x2="1" y2="1"><stop offset="0" stop-color="#fff" stop-opacity=".35"/><stop offset=".6" stop-color="#fff" stop-opacity="0"/></linearGradient>');
}

// a little voxel island under a blue sky
function crafti() {
  const s = 21, ox = 150, oy = 120, k = 0.866;
  const H = [
    [1, 1, 2, 2, 1, 0], [1, 2, 3, 3, 2, 1], [2, 3, 4, 3, 2, 1],
    [1, 2, 3, 2, 2, 1], [1, 1, 2, 2, 1, 1], [0, 1, 1, 1, 1, 0],
  ];
  const cols = [];
  H.forEach((row, i) => row.forEach((h, j) => cols.push([i, j, h])));
  cols.push([2, 2, 6, 'leaf'], [1, 2, 5, 'leaf'], [2, 1, 5, 'leaf']);   // a tree on the top
  cols.sort((a, b) => a[0] + a[1] - (b[0] + b[1]) || a[2] - b[2]);
  let g = '';
  const cube = (i, j, h, kind) => {
    const px = ox + (i - j) * s * k, py = oy + (i + j) * s * 0.5 - h * s;
    const top = { grass: '#74c94e', dirt: '#9a6a3a', leaf: '#3e9b3a', trunk: '#7a5230' }[kind];
    const left = { grass: '#8a5a2c', dirt: '#7a4f28', leaf: '#2f7d2c', trunk: '#5e3e22' }[kind];
    const right = { grass: '#6e4521', dirt: '#5f3c1e', leaf: '#256824', trunk: '#4a301a' }[kind];
    g += `<polygon points="${pts([[px - s * k, py], [px, py + s / 2], [px, py + s * 1.5], [px - s * k, py + s]])}" fill="${left}"/>`;
    g += `<polygon points="${pts([[px, py + s / 2], [px + s * k, py], [px + s * k, py + s], [px, py + s * 1.5]])}" fill="${right}"/>`;
    g += `<polygon points="${pts([[px, py - s / 2], [px + s * k, py], [px, py + s / 2], [px - s * k, py]])}" fill="${top}"/>`;
    if (kind === 'grass') g += `<polygon points="${pts([[px - s * k, py], [px, py + s / 2], [px, py + s * 0.72], [px - s * k, py + s * 0.22]])}" fill="#5fae3f"/>` +
      `<polygon points="${pts([[px, py + s / 2], [px + s * k, py], [px + s * k, py + s * 0.22], [px, py + s * 0.72]])}" fill="#4f9634"/>`;
  };
  for (const [i, j, h, leaf] of cols) {
    if (leaf) { cube(i, j, h, 'leaf'); continue; }
    for (let z = 0; z <= h; z++) cube(i, j, z, z === h ? 'grass' : 'dirt');
    if (i === 2 && j === 2) for (let z = h + 1; z < 6; z++) cube(i, j, z, 'trunk');
  }
  const clouds = '<g fill="#fff" fill-opacity=".85"><rect x="196" y="30" width="54" height="12" rx="2"/><rect x="208" y="22" width="26" height="10" rx="2"/>' +
    '<rect x="34" y="78" width="40" height="10" rx="2"/><rect x="44" y="71" width="18" height="8" rx="2"/></g>';
  return url(
    `<rect width="300" height="300" fill="url(#cs)"/><rect x="236" y="58" width="26" height="26" fill="#fff6c2"/>${clouds}${g}` +
    text('CRAFTI', 24, 278, 40, '#fff', 'letter-spacing="1" stroke="#1d3a14" stroke-width="6" paint-order="stroke"'),
    '<linearGradient id="cs" x2="0" y2="1"><stop offset="0" stop-color="#5ab8f5"/><stop offset=".7" stop-color="#c9ecff"/><stop offset="1" stop-color="#e9f8ff"/></linearGradient>');
}

// bubbles of gas, one with a trapped baddie
function methane() {
  const bubbles = [[58, 70, 26], [232, 52, 18], [250, 150, 34], [40, 176, 16], [266, 222, 10], [96, 32, 10], [270, 92, 8]];
  let g = '';
  for (const [x, y, r] of bubbles) g += `<circle cx="${x}" cy="${y}" r="${r}" fill="#fff" fill-opacity=".1" stroke="#fff" stroke-opacity=".55" stroke-width="2"/>` +
    `<ellipse cx="${x - r * 0.38}" cy="${y - r * 0.42}" rx="${r * 0.26}" ry="${r * 0.14}" transform="rotate(-35 ${x - r * 0.38} ${y - r * 0.42})" fill="#fff" fill-opacity=".7"/>`;
  const big = '<circle cx="146" cy="128" r="66" fill="url(#mb)" stroke="#fff" stroke-opacity=".7" stroke-width="3"/>' +
    '<g transform="translate(146 136) rotate(-8)">' +
    '<path d="M-30 18 Q-34 -26 0 -30 Q34 -26 30 18 L22 10 L14 18 L6 10 L-2 18 L-10 10 L-18 18 L-26 10 Z" fill="#ffd23f"/>' +
    '<circle cx="-11" cy="-8" r="8" fill="#fff"/><circle cx="11" cy="-8" r="8" fill="#fff"/><circle cx="-9" cy="-6" r="3.5" fill="#2a0f5c"/><circle cx="13" cy="-6" r="3.5" fill="#2a0f5c"/>' +
    '<path d="M-8 6 Q0 12 8 6" stroke="#2a0f5c" stroke-width="3" fill="none" stroke-linecap="round"/></g>' +
    '<ellipse cx="116" cy="92" rx="18" ry="9" transform="rotate(-35 116 92)" fill="#fff" fill-opacity=".75"/>';
  return url(
    `<rect width="300" height="300" fill="url(#mg)"/>${g}${big}` +
    text('SUPER METHANE', 24, 238, 16, '#ffd23f', 'letter-spacing="3"') + text('BROTHERS', 22, 274, 40, '#fff', 'letter-spacing="-1"'),
    '<radialGradient id="mg" cx=".5" cy=".38" r=".8"><stop offset="0" stop-color="#ff7ac8"/><stop offset=".55" stop-color="#7a2fe0"/><stop offset="1" stop-color="#25104f"/></radialGradient>' +
    '<radialGradient id="mb" cx=".4" cy=".35" r=".7"><stop offset="0" stop-color="#fff" stop-opacity=".25"/><stop offset="1" stop-color="#fff" stop-opacity=".06"/></radialGradient>');
}

// the classic colour triangle of a graphics test
function testScene() {
  const tri = '150,44 254,214 46,214';
  return url(
    `<rect width="300" height="300" fill="#07070a"/>` +
    `<g stroke="#ffffff" stroke-opacity=".06">${Array.from({ length: 11 }, (_, i) => `<line x1="${i * 30}" y1="0" x2="${i * 30}" y2="300"/><line x1="0" y1="${i * 30}" x2="300" y2="${i * 30}"/>`).join('')}</g>` +
    `<g style="mix-blend-mode:screen"><polygon points="${tri}" fill="url(#tr)"/><polygon points="${tri}" fill="url(#tg)" style="mix-blend-mode:screen"/><polygon points="${tri}" fill="url(#tb)" style="mix-blend-mode:screen"/></g>` +
    text('TEST SCENE', 24, 262, 26, '#fff', 'font-family="ui-monospace,Menlo,Consolas,monospace" letter-spacing="2"') +
    text('GX · HOMEBREW', 24, 282, 11, '#8a8f9c', 'font-family="ui-monospace,Menlo,Consolas,monospace" letter-spacing="3"'),
    '<linearGradient id="tr" x1="150" y1="44" x2="150" y2="214" gradientUnits="userSpaceOnUse"><stop offset="0" stop-color="#ff2a2a"/><stop offset="1" stop-color="#ff2a2a" stop-opacity="0"/></linearGradient>' +
    '<linearGradient id="tg" x1="254" y1="214" x2="98" y2="129" gradientUnits="userSpaceOnUse"><stop offset="0" stop-color="#2aff5a"/><stop offset="1" stop-color="#2aff5a" stop-opacity="0"/></linearGradient>' +
    '<linearGradient id="tb" x1="46" y1="214" x2="202" y2="129" gradientUnits="userSpaceOnUse"><stop offset="0" stop-color="#3a6bff"/><stop offset="1" stop-color="#3a6bff" stop-opacity="0"/></linearGradient>');
}

// a speed gauge pinned past the red line
function benchmark() {
  const cx = 150, cy = 150, r = 92, a0 = 215, a1 = -35;
  const at = (deg, rr) => [cx + Math.cos((deg * Math.PI) / 180) * rr, cy - Math.sin((deg * Math.PI) / 180) * rr];
  let ticks = '';
  for (let i = 0; i <= 20; i++) {
    const d = a0 + ((a1 - a0) * i) / 20, [x1, y1] = at(d, r - (i % 5 ? 8 : 16)), [x2, y2] = at(d, r);
    ticks += `<line x1="${x1}" y1="${y1}" x2="${x2}" y2="${y2}" stroke="${i > 15 ? '#ff5470' : '#9fb3d1'}" stroke-width="${i % 5 ? 2 : 3.5}" stroke-linecap="round"/>`;
  }
  const [sx, sy] = at(a0, r + 10), [ex, ey] = at(a1, r + 10);
  const [nx, ny] = at(-22, r - 20);
  return url(
    `<rect width="300" height="300" fill="url(#cg)"/>` +
    `<path d="M${sx} ${sy} A${r + 10} ${r + 10} 0 1 1 ${ex} ${ey}" fill="none" stroke="url(#ca)" stroke-width="6" stroke-linecap="round"/>${ticks}` +
    `<line x1="${cx}" y1="${cy}" x2="${nx}" y2="${ny}" stroke="#fff" stroke-width="5" stroke-linecap="round"/><circle cx="${cx}" cy="${cy}" r="11" fill="#fff"/><circle cx="${cx}" cy="${cy}" r="5" fill="#10233a"/>` +
    text('210%', 150, 202, 26, '#fff', 'text-anchor="middle" font-family="ui-monospace,Menlo,Consolas,monospace"') +
    text('CPU BENCHMARK', 24, 272, 26, '#fff', 'letter-spacing="-.5"'),
    '<linearGradient id="cg" x2="0" y2="1"><stop offset="0" stop-color="#0f1b2e"/><stop offset="1" stop-color="#060a12"/></linearGradient>' +
    '<linearGradient id="ca" x2="1"><stop offset="0" stop-color="#35d6ff"/><stop offset=".6" stop-color="#7c6cf0"/><stop offset="1" stop-color="#ff5470"/></linearGradient>');
}

// any other disc: colours from its name, the title set large
function generic(name, title) {
  let h = 0; for (const c of name) h = (h * 31 + c.charCodeAt(0)) >>> 0; h %= 360;
  const words = title.toUpperCase().split(/\s+/).filter(Boolean), lines = [];
  for (const w of words) { const l = lines[lines.length - 1]; if (l && (l + ' ' + w).length <= 11) lines[lines.length - 1] += ' ' + w; else lines.push(w); }
  const shown = lines.slice(0, 4), size = shown.some((l) => l.length > 8) ? 26 : 34;
  const y0 = 276 - (shown.length - 1) * size * 1.05;
  const t = shown.map((l, i) => text(l.length > 13 ? l.slice(0, 12) + '…' : l, 22, y0 + i * size * 1.05, size, '#fff', 'letter-spacing="-.5"')).join('');
  const rings = [140, 112, 84, 56].map((rr, i) => `<circle cx="236" cy="78" r="${rr}" fill="none" stroke="#fff" stroke-opacity="${0.05 + i * 0.04}" stroke-width="${2 + i}"/>`).join('');
  return url(`<rect width="300" height="300" fill="url(#gg)"/>${rings}<circle cx="236" cy="78" r="22" fill="#fff" fill-opacity=".18"/>${t}`,
    `<linearGradient id="gg" x2="1" y2="1"><stop offset="0" stop-color="hsl(${h} 65% 42%)"/><stop offset="1" stop-color="hsl(${(h + 50) % 360} 70% 14%)"/></linearGradient>`);
}

const ART = { blockamok, crafti, methane, test: testScene, bench: benchmark };
const cache = new Map();
/** Cover art for a disc: `key` names a bundled game's art; anything else is drawn from `name`. */
// Bundled games use real frames captured from the game itself (web/img/covers); the drawings above
// remain as a fallback and for discs people bring themselves.
const PHOTO = new Set(['blockamok', 'crafti', 'methane', 'test', 'bench']);
export function coverFor(key, name, title) {
  if (PHOTO.has(key)) return `web/img/covers/${key}.jpg`;
  const id = ART[key] ? key : 'n:' + name;
  if (!cache.has(id)) cache.set(id, ART[key] ? ART[key]() : generic(name, title || name));
  return cache.get(id);
}
