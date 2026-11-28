#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generates gc-webgpu's own GameCube test programs (original work; no SDK, no libogc):

  testrom/gxtest.dol   - GX test scene; the CPU idles between frames (like a light game)
  testrom/gxbench.dol  - same scene, but the main loop never idles: it recomputes a Mandelbrot
                         texture with floating point as fast as it can (CPU-bound benchmark)

The PowerPC code is assembled by the tiny assembler below. Everything the graphics chip is asked
to do is a byte stream ("display list") built here in Python; the PowerPC program only copies
streams into the GX FIFO once per video field, from the vertical-retrace interrupt.
"""
import math, os, struct, sys

# ----------------------------------------------------------------------------- PowerPC assembler
class Asm:
    def __init__(self, base):
        self.base, self.words, self.labels, self.fix = base, [], {}, []
    def pc(self): return self.base + 4 * len(self.words)
    def label(self, n): assert n not in self.labels, n; self.labels[n] = self.pc()
    def w(self, v): self.words.append(v & 0xFFFFFFFF)
    def bytes(self):
        for i, kind, name in self.fix:
            d = self.labels[name] - (self.base + 4 * i)
            if kind == 'b': assert -(1 << 25) <= d < (1 << 25); self.words[i] |= d & 0x03FFFFFC
            else: assert -(1 << 15) <= d < (1 << 15); self.words[i] |= d & 0xFFFC
        return b''.join(struct.pack('>I', x) for x in self.words)
    # D-forms
    def _d(self, op, rt, ra, imm): self.w(op << 26 | rt << 21 | ra << 16 | (imm & 0xFFFF))
    def addi(s, rd, ra, v): s._d(14, rd, ra, v)
    def addis(s, rd, ra, v): s._d(15, rd, ra, v)
    def li(s, rd, v): s._d(14, rd, 0, v)
    def lis(s, rd, v): s._d(15, rd, 0, v)
    def ori(s, ra, rs, v): s._d(24, rs, ra, v)
    def xoris(s, ra, rs, v): s._d(27, rs, ra, v)
    def andi_(s, ra, rs, v): s._d(28, rs, ra, v)
    def mulli(s, rd, ra, v): s._d(7, rd, ra, v)
    def li32(s, rd, v):
        v &= 0xFFFFFFFF
        s.lis(rd, v >> 16)
        if v & 0xFFFF: s.ori(rd, rd, v & 0xFFFF)
    def lwz(s, rd, d, ra): s._d(32, rd, ra, d)
    def lbz(s, rd, d, ra): s._d(34, rd, ra, d)
    def stw(s, rs, d, ra): s._d(36, rs, ra, d)
    def stb(s, rs, d, ra): s._d(38, rs, ra, d)
    def sth(s, rs, d, ra): s._d(44, rs, ra, d)
    def lfs(s, fd, d, ra): s._d(48, fd, ra, d)
    def lfd(s, fd, d, ra): s._d(50, fd, ra, d)
    def stfs(s, fs, d, ra): s._d(52, fs, ra, d)
    def cmpwi(s, ra, v, cr=0): s._d(11, cr << 2, ra, v)
    # X-forms (opcode 31)
    def _x(self, a, b, c, xo, rc=0): self.w(31 << 26 | a << 21 | b << 16 | c << 11 | xo << 1 | rc)
    def add(s, rd, ra, rb): s._x(rd, ra, rb, 266)
    def subf(s, rd, ra, rb): s._x(rd, ra, rb, 40)
    def mullw(s, rd, ra, rb): s._x(rd, ra, rb, 235)
    def and_(s, ra, rs, rb): s._x(rs, ra, rb, 28)
    def or_(s, ra, rs, rb): s._x(rs, ra, rb, 444)
    def xor(s, ra, rs, rb): s._x(rs, ra, rb, 316)
    def mr(s, ra, rs): s.or_(ra, rs, rs)
    def cmpw(s, ra, rb, cr=0): s._x(cr << 2, ra, rb, 0)
    def stbx(s, rs, ra, rb): s._x(rs, ra, rb, 215)
    def lbzx(s, rd, ra, rb): s._x(rd, ra, rb, 87)
    def lfsx(s, fd, ra, rb): s._x(fd, ra, rb, 535)
    def mfspr(s, rd, spr): s._x(rd, spr & 31, spr >> 5, 339)
    def mtspr(s, spr, rs): s._x(rs, spr & 31, spr >> 5, 467)
    def mfmsr(s, rd): s._x(rd, 0, 0, 83)
    def mtmsr(s, rs): s._x(rs, 0, 0, 146)
    def mfcr(s, rd): s._x(rd, 0, 0, 19)
    def mtcr(s, rs): s.w(31 << 26 | rs << 21 | 0xFF << 12 | 144 << 1)
    def rlwinm(s, ra, rs, sh, mb, me): s.w(21 << 26 | rs << 21 | ra << 16 | sh << 11 | mb << 6 | me << 1)
    def slwi(s, ra, rs, n): s.rlwinm(ra, rs, n, 0, 31 - n)
    def srwi(s, ra, rs, n): s.rlwinm(ra, rs, 32 - n, n, 31)
    # branches
    def b(s, l): s.fix.append((len(s.words), 'b', l)); s.w(18 << 26)
    def bl(s, l): s.fix.append((len(s.words), 'b', l)); s.w(18 << 26 | 1)
    def _bc(s, bo, bi, l): s.fix.append((len(s.words), 'c', l)); s.w(16 << 26 | bo << 21 | bi << 16)
    def beq(s, l, cr=0): s._bc(12, cr * 4 + 2, l)
    def bne(s, l, cr=0): s._bc(4, cr * 4 + 2, l)
    def blt(s, l, cr=0): s._bc(12, cr * 4, l)
    def bge(s, l, cr=0): s._bc(4, cr * 4, l)
    def bgt(s, l, cr=0): s._bc(12, cr * 4 + 1, l)
    def bdnz(s, l): s._bc(16, 0, l)
    def blr(s): s.w(0x4E800020)
    def rfi(s): s.w(0x4C000064)
    # floating point
    def _a(self, op, fd, fa, fb, fc, xo): self.w(op << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | xo << 1)
    def fadds(s, d, a, b): s._a(59, d, a, b, 0, 21)
    def fsubs(s, d, a, b): s._a(59, d, a, b, 0, 20)
    def fmuls(s, d, a, c): s._a(59, d, a, 0, c, 25)
    def fsub(s, d, a, b): s._a(63, d, a, b, 0, 20)
    def fmr(s, d, b): s.w(63 << 26 | d << 21 | b << 11 | 72 << 1)
    def fcmpu(s, a, b, cr=0): s.w(63 << 26 | cr << 23 | a << 16 | b << 11)

LR, CTR, SRR0, SRR1 = 8, 9, 26, 27

# ----------------------------------------------------------------------------- memory map
CODE = 0x80004000      # program text
DATA = 0x80010000      # all data (display lists, tables, textures)
FIFO = 0x00200000      # GX FIFO in RAM (physical), 64 KiB
FIFO_SIZE = 0x10000
XFB = 0x00300000       # external framebuffer (physical), 640x480 YUYV
COPYTEX = 0x00400000   # EFB-copy texture destination (physical)
W, H = 640, 480

class Data:
    """Data section builder; everything 32-byte aligned (GX wants that for textures and lists)."""
    def __init__(self, base): self.base, self.buf, self.sym = base, bytearray(), {}
    def add(self, name, b, align=32):
        while len(self.buf) % align: self.buf.append(0)
        self.sym[name] = self.base + len(self.buf)
        self.buf += b
        return self.sym[name]
    def phys(self, name): return self.sym[name] & 0x01FFFFFF

# ----------------------------------------------------------------------------- GX stream helpers
def f32(*v): return b''.join(struct.pack('>f', x) for x in v)
def u32(*v): return b''.join(struct.pack('>I', x & 0xFFFFFFFF) for x in v)
def bp(reg, val): return bytes([0x61, reg]) + struct.pack('>I', val & 0xFFFFFF)[1:]
def cp(reg, val): return bytes([0x08, reg]) + struct.pack('>I', val & 0xFFFFFFFF)
def xf(addr, payload):
    n = len(payload) // 4
    return bytes([0x10]) + struct.pack('>HH', n - 1, addr) + payload
def pad32(b, fill=0):
    return b + bytes([fill]) * (-len(b) % 32)

# TEV argument names (see Dolphin's BPMemory.h)
CC = dict(CPREV=0, APREV=1, C0=2, A0=3, C1=4, A1=5, C2=6, A2=7, TEXC=8, TEXA=9, RASC=10, RASA=11, ONE=12, HALF=13, KONST=14, ZERO=15)
CA = dict(APREV=0, A0=1, A1=2, A2=3, TEXA=4, RASA=5, KONST=6, ZERO=7)
def tev_color(stage, a, b, c, d, bias=0, sub=0, clamp=1, scale=0, dest=0):
    return bp(0xC0 + 2 * stage, CC[d] | CC[c] << 4 | CC[b] << 8 | CC[a] << 12 | bias << 16 | sub << 18 | clamp << 19 | scale << 20 | dest << 22)
def tev_alpha(stage, a, b, c, d, bias=0, sub=0, clamp=1, scale=0, dest=0, rswap=0, tswap=0):
    return bp(0xC1 + 2 * stage, rswap | tswap << 2 | CA[d] << 4 | CA[c] << 7 | CA[b] << 10 | CA[a] << 13 | bias << 16 | sub << 18 | clamp << 19 | scale << 20 | dest << 22)
def tev_order(pair, s0, s1=(0, 0, 0, 7)):
    """each stage: (texmap, texcoord, tex_enable, colorchan) ; colorchan 0=color0 1=color1 7=zero"""
    f = lambda t: t[0] | t[1] << 3 | t[2] << 6 | t[3] << 7
    return bp(0x28 + pair, f(s0) | f(s1) << 12)
def tev_reg(i, r, g, b, a, konst=0):
    return bp(0xE0 + 2 * i, (r & 0x7FF) | (a & 0x7FF) << 12 | konst << 23) + bp(0xE1 + 2 * i, (b & 0x7FF) | (g & 0x7FF) << 12 | konst << 23)
def genmode(ntex, nchan, ntev, cull=0, nind=0):
    return bp(0x00, ntex | nchan << 4 | (ntev - 1) << 10 | cull << 14 | nind << 16)
def alpha_test(c0=7, r0=0, logic=0, c1=7, r1=0): return bp(0xF3, r0 | r1 << 8 | c0 << 16 | c1 << 19 | logic << 22)
def zmode(test, func, write): return bp(0x40, test | func << 1 | write << 4)
def blend(enable=0, src=1, dst=0, sub=0, logic=0, logicmode=3, color=1, alpha=1):
    return bp(0x41, enable | logic << 1 | color << 3 | alpha << 4 | dst << 5 | src << 8 | sub << 11 | logicmode << 12)
def tex_setup(unit, sym_phys, w, h, fmt, wrap=0, linear=0, tlut=None):
    r = unit & 3; hi = 0x20 if unit >= 4 else 0
    out = bp(0x80 + hi + r, wrap | wrap << 2 | linear << 4 | (4 if linear else 0) << 5)
    out += bp(0x84 + hi + r, 0)
    out += bp(0x88 + hi + r, (w - 1) | (h - 1) << 10 | fmt << 20)
    out += bp(0x94 + hi + r, sym_phys >> 5)
    if tlut is not None: out += bp(0x98 + hi + r, tlut[0] | tlut[1] << 10)
    out += bp(0x30 + 2 * unit, w - 1) + bp(0x31 + 2 * unit, h - 1)   # texcoord scale for coord == unit
    return out
def load_tlut(src_phys, tmem_off, n16): return bp(0x64, src_phys >> 5) + bp(0x65, tmem_off | n16 << 10)
def texgens(n, rows=(5, 6), kinds=None):
    out = xf(0x103F, u32(n))
    for i in range(n):
        out += xf(0x1040 + i, u32(kinds[i] if kinds else rows[i] << 7))
        out += xf(0x1050 + i, u32(61))
    return out
def chan(i, matsrc=1, light=0, mask=0, ambsrc=0, diff=0, attn=0):
    v = matsrc | light << 1 | (mask & 15) << 2 | ambsrc << 6 | diff << 7 | attn << 9 | (mask >> 4) << 11
    return xf(0x100E + i, u32(v)) + xf(0x1010 + i, u32(matsrc))     # alpha channel: unlit
def float20(x):
    return struct.unpack('>I', struct.pack('>f', x))[0] >> 12
def fog(kind, start, end, near, far, color):
    if kind == 0: return bp(0xEE, 0) + bp(0xEF, 0) + bp(0xF0, 0) + bp(0xF1, 0) + bp(0xF2, 0)
    A = (far * near) / ((far - near) * (end - start)); B = far / (far - near); C = start / (end - start)
    mant, expn = B, 0
    while mant > 1.0: mant /= 2; expn += 1
    while 0 < mant < 0.5: mant *= 2; expn -= 1
    a = A / (2 ** (expn + 1))
    return (bp(0xEE, float20(a)) + bp(0xEF, int(mant * 8388638)) + bp(0xF0, expn + 1) +
            bp(0xF1, float20(C) | kind << 21) + bp(0xF2, color))

# vertex descriptors: we use three vertex formats
#  fmt0: pos xyz f32, normal f32, color0 rgba8, tex0 st f32          (3D objects)
#  fmt1: pos xy s16, color0 rgba8, tex0 st f32, tex1 st f32          (2D quads)
#  fmt2: pos xy s16, color0 rgb565                                   (flat 2D shapes, lines, points)
def vat():
    out = b''
    a0 = 1 | 4 << 1 | 0 << 9 | 4 << 10 | 1 << 13 | 5 << 14 | 1 << 21 | 4 << 22 | 1 << 30
    a1 = 0 | 3 << 1 | 1 << 13 | 5 << 14 | 1 << 21 | 4 << 22 | 1 << 30
    a2 = 0 | 3 << 1 | 0 << 13 | 0 << 14 | 1 << 30
    b = 1 | 4 << 1 | 1 << 31
    for i, a in enumerate((a0, a1, a2)):
        out += cp(0x70 + i, a) + cp(0x80 + i, b) + cp(0x90 + i, 0)
    return out
def vcd(pos=1, nrm=0, col0=1, tex0=0, tex1=0):
    lo = pos << 9 | nrm << 11 | col0 << 13
    hi = tex0 | tex1 << 2
    nc, nn, nt = (1 if col0 else 0), (1 if nrm else 0), (1 if tex0 else 0) + (1 if tex1 else 0)
    return cp(0x50, lo) + cp(0x60, hi) + xf(0x1008, u32(nc | nn << 2 | nt << 4))
def matidx(pos, tex=60):
    a = pos | tex << 6 | tex << 12 | tex << 18 | tex << 24
    b = tex | tex << 6 | tex << 12 | tex << 18
    return cp(0x30, a) + cp(0x40, b) + xf(0x1018, u32(a, b))
def prim(kind, fmt, verts):
    return bytes([kind | fmt]) + struct.pack('>H', len(verts)) + b''.join(verts)
QUADS, TRIS, TRISTRIP, TRIFAN, LINES, LINESTRIP, POINTS = 0x80, 0x90, 0x98, 0xA0, 0xA8, 0xB0, 0xB8
def v2(x, y, rgba, st=None, st1=None):
    out = struct.pack('>hh', x, y) + bytes(rgba)
    if st is not None: out += f32(*st)
    if st1 is not None: out += f32(*st1)
    return out
def v2c(x, y, rgb):
    r, g, b = rgb
    return struct.pack('>hhH', x, y, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
def quad2(x, y, w, h, rgba=(255, 255, 255, 255), uv=(0, 0, 1, 1), uv1=None, cols=None):
    c = cols or [rgba] * 4
    pts = [(x, y, uv[0], uv[1]), (x + w, y, uv[2], uv[1]), (x + w, y + h, uv[2], uv[3]), (x, y + h, uv[0], uv[3])]
    vs = []
    for i, (px, py, s, t) in enumerate(pts):
        s1 = None
        if uv1: s1 = ((uv1[0], uv1[2])[i in (1, 2)], (uv1[1], uv1[3])[i in (2, 3)])
        vs.append(v2(px, py, c[i], (s, t), s1))
    return vs

def ortho(l, r, t, b, n, f):
    return xf(0x1020, f32(2 / (r - l), -(r + l) / (r - l), 2 / (t - b), -(t + b) / (t - b), -1 / (f - n), -f / (f - n)) + u32(1))
def persp(fovy, aspect, n, f):
    cot = 1 / math.tan(math.radians(fovy) / 2)
    return xf(0x1020, f32(cot / aspect, 0, cot, 0, -n / (f - n), -(f * n) / (f - n)) + u32(0))
def viewport(x, y, w, h):
    return xf(0x101A, f32(w / 2, -h / 2, 16777215.0, x + w / 2 + 342, y + h / 2 + 342, 16777215.0))
def scissor(x, y, w, h):
    return bp(0x20, (y + 342) | (x + 342) << 12) + bp(0x21, (y + h - 1 + 342) | (x + w - 1 + 342) << 12) + bp(0x59, 171 | 171 << 10)

# ----------------------------------------------------------------------------- texture encoders
def tile(w, h, bw, bh, px):
    """iterate pixels in GameCube block order"""
    for by in range(0, h, bh):
        for bx in range(0, w, bw):
            for y in range(by, by + bh):
                for x in range(bx, bx + bw):
                    yield px(x, y)
def rgb565(c): return (c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3
def rgb5a3(c):
    r, g, b, a = c
    if a >= 224: return 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3
    return (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4
def enc(fmt, w, h, px, palette=None):
    lum = lambda c: (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8
    if fmt == 0:   # I4
        v = list(tile(w, h, 8, 8, lambda x, y: lum(px(x, y)) >> 4)); return bytes(v[i] << 4 | v[i + 1] for i in range(0, len(v), 2))
    if fmt == 1: return bytes(tile(w, h, 8, 4, lambda x, y: lum(px(x, y))))
    if fmt == 2: return bytes(tile(w, h, 8, 4, lambda x, y: (px(x, y)[3] >> 4) << 4 | lum(px(x, y)) >> 4))
    if fmt == 3: return b''.join(tile(w, h, 4, 4, lambda x, y: bytes([px(x, y)[3], lum(px(x, y))])))
    if fmt == 4: return b''.join(tile(w, h, 4, 4, lambda x, y: struct.pack('>H', rgb565(px(x, y)))))
    if fmt == 5: return b''.join(tile(w, h, 4, 4, lambda x, y: struct.pack('>H', rgb5a3(px(x, y)))))
    if fmt == 6:
        out = bytearray()
        for by in range(0, h, 4):
            for bx in range(0, w, 4):
                blk = [px(x, y) for y in range(by, by + 4) for x in range(bx, bx + 4)]
                out += b''.join(bytes([c[3], c[0]]) for c in blk) + b''.join(bytes([c[1], c[2]]) for c in blk)
        return bytes(out)
    if fmt == 8:   # CI4
        v = list(tile(w, h, 8, 8, lambda x, y: palette(x, y))); return bytes(v[i] << 4 | v[i + 1] for i in range(0, len(v), 2))
    if fmt == 9: return bytes(tile(w, h, 8, 4, lambda x, y: palette(x, y)))
    if fmt == 14:  # CMPR: 8x8 macro blocks of four DXT1 blocks
        out = bytearray()
        for by in range(0, h, 8):
            for bx in range(0, w, 8):
                for sy, sx in ((0, 0), (0, 4), (4, 0), (4, 4)):
                    blk = [px(bx + sx + x, by + sy + y) for y in range(4) for x in range(4)]
                    hi = max(blk, key=lum); lo = min(blk, key=lum)
                    c0, c1 = rgb565(hi), rgb565(lo)
                    if c0 < c1: c0, c1, hi, lo = c1, c0, lo, hi
                    if c0 == c1: out += struct.pack('>HHI', c0, c1, 0); continue
                    pal = [hi, lo, [(2 * hi[i] + lo[i]) // 3 for i in range(3)], [(hi[i] + 2 * lo[i]) // 3 for i in range(3)]]
                    bits = 0
                    for c in blk:
                        k = min(range(4), key=lambda j: sum((pal[j][i] - c[i]) ** 2 for i in range(3)))
                        bits = bits << 2 | k
                    out += struct.pack('>HHI', c0, c1, bits)
        return bytes(out)
    raise ValueError(fmt)

def tex_pattern(kind):
    def checker(x, y):
        k = ((x >> 3) ^ (y >> 3)) & 1
        return (255, 255, 255, 255) if k else (40, 90, 200, 255)
    def gradient(x, y): return (x * 4 & 255, y * 4 & 255, 255 - x * 4 & 255, 255)
    def rings(x, y):
        d = math.hypot(x - 31.5, y - 31.5)
        a = 255 if d < 30 else 0
        v = int(127 + 127 * math.cos(d * 0.55))
        return (v, 255 - v, 64 + v // 2, a)
    def glyph(x, y):        # soft round blob with alpha falloff
        d = math.hypot(x - 31.5, y - 31.5) / 31.5
        a = max(0, min(255, int((1 - d) * 400)))
        return (255, 200 - int(d * 150) & 255, 60, a)
    def stripes(x, y): return (255, 220, 0, 255) if (x + y) // 6 % 2 else (20, 20, 20, 255)
    def bumps(x, y):        # two-channel offset map for indirect texturing (stored IA8: A=s, I=t)
        s = int(127 + 60 * math.sin(y * math.pi / 8)); t = int(127 + 60 * math.cos(x * math.pi / 8))
        return (t, t, t, s)
    return dict(checker=checker, gradient=gradient, rings=rings, glyph=glyph, stripes=stripes, bumps=bumps)[kind]

# ----------------------------------------------------------------------------- 3D maths
def mat_mul(a, b): return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]
def rot(ax, t):
    c, s = math.cos(t), math.sin(t)
    if ax == 'x': return [[1, 0, 0, 0], [0, c, -s, 0], [0, s, c, 0], [0, 0, 0, 1]]
    if ax == 'y': return [[c, 0, s, 0], [0, 1, 0, 0], [-s, 0, c, 0], [0, 0, 0, 1]]
    return [[c, -s, 0, 0], [s, c, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]
def trans(x, y, z): return [[1, 0, 0, x], [0, 1, 0, y], [0, 0, 1, z], [0, 0, 0, 1]]
def scale(s): return [[s, 0, 0, 0], [0, s, 0, 0], [0, 0, s, 0], [0, 0, 0, 1]]
def m34(m): return f32(*(m[0] + m[1] + m[2]))
def m33(m): return f32(*(m[0][:3] + m[1][:3] + m[2][:3]))
IDENT = [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]

def cube_verts(size=1.0, uvs=1.0):
    faces = [((0, 0, 1), (1, 0, 0), (0, 1, 0)), ((0, 0, -1), (-1, 0, 0), (0, 1, 0)), ((1, 0, 0), (0, 0, -1), (0, 1, 0)),
             ((-1, 0, 0), (0, 0, 1), (0, 1, 0)), ((0, 1, 0), (1, 0, 0), (0, 0, -1)), ((0, -1, 0), (1, 0, 0), (0, 0, 1))]
    cols = [(255, 80, 80, 255), (80, 255, 80, 255), (90, 120, 255, 255), (255, 255, 80, 255), (255, 80, 255, 255), (80, 255, 255, 255)]
    out = []
    for (n, u, v), col in zip(faces, cols):
        for su, sv, s, t in ((-1, 1, 0, 0), (1, 1, 1, 0), (1, -1, 1, 1), (-1, -1, 0, 1)):
            p = [size * (n[i] + su * u[i] + sv * v[i]) for i in range(3)]
            out.append(f32(*p) + f32(*n) + bytes(col) + f32(s * uvs, t * uvs))
    return out

# ----------------------------------------------------------------------------- the scene
NFRAMES = 256
MAND_W = 64

def build(bench):
    D = Data(DATA)
    P = D.phys
    # --- textures
    S = 64
    tex = {}
    def add_tex(name, fmt, kind, pal=None, size=S):
        tex[name] = (D.add('tex_' + name, enc(fmt, size, size, tex_pattern(kind), pal)), fmt, size)
    add_tex('i4', 0, 'rings'); add_tex('i8', 1, 'gradient'); add_tex('ia4', 2, 'glyph'); add_tex('ia8', 3, 'rings')
    add_tex('565', 4, 'checker'); add_tex('5a3', 5, 'glyph'); add_tex('rgba8', 6, 'gradient'); add_tex('cmpr', 14, 'rings')
    add_tex('bump', 3, 'bumps'); add_tex('stripes', 4, 'stripes')
    add_tex('ci4', 8, 'rings', lambda x, y: ((x >> 2) + (y >> 2)) & 15)
    add_tex('ci8', 9, 'rings', lambda x, y: int(math.hypot(x - 32, y - 32) * 8) & 255)
    D.add('tlut4', b''.join(struct.pack('>H', rgb5a3((i * 17, 255 - i * 17, (i * 40) & 255, 255 if i % 5 else 96))) for i in range(16)))
    D.add('tlut8', b''.join(struct.pack('>H', rgb565((int(127 + 127 * math.sin(i * .1)), int(127 + 127 * math.sin(i * .13 + 2)), int(127 + 127 * math.sin(i * .07 + 4))))) for i in range(256)))
    D.add('tex_mand', bytes(MAND_W * MAND_W))
    def T(unit, name, **kw): a, fmt, size = tex[name]; return tex_setup(unit, a & 0x01FFFFFF, size, size, fmt, **kw)

    # --- common state (start of every frame)
    setup = b''
    setup += bp(0xFE, 0xFFFFFF)
    setup += vat() + matidx(0)
    setup += xf(0x1005, u32(0)) + xf(0x1012, u32(0)) + xf(0x1009, u32(1))
    setup += xf(0x100A, u32(0x404040FF, 0x000000FF, 0xFFFFFFFF, 0xFFFFFFFF))        # ambient x2, material x2
    setup += chan(0) + chan(1)
    setup += xf(0x00F0, m34(IDENT))                                                # tex matrix slot 60 = identity
    setup += xf(0x0500 + 61 * 4, m34(IDENT))                                       # post matrix 61 = identity
    setup += xf(36, m34(IDENT))                                                    # pos matrix index 9 = identity (2D)
    setup += viewport(0, 0, W, H) + scissor(0, 0, W, H)
    setup += bp(0x22, 0x000606) + bp(0x43, 0x000041) + bp(0x44, 3) + bp(0x68, 0)   # RGBA6_Z24, early z
    setup += bp(0x0F, 0) + bp(0x27, 0) + bp(0x25, 0) + bp(0x26, 0)
    for i in range(16): setup += bp(0x10 + i, 0)
    for i in range(4): setup += bp(0xF6 + 2 * i, 0 | 1 << 2) + bp(0xF7 + 2 * i, 2 | 3 << 2)
    setup += bp(0xF4, 0) + bp(0xF5, 0) + bp(0x42, 0)
    setup += fog(0, 0, 0, 0, 0, 0)
    for i in range(8): setup += bp(0x30 + 2 * i, 0) + bp(0x31 + 2 * i, 0)
    setup += bp(0x4F, 0x0000 | 0x18) + bp(0x50, 0x2038) + bp(0x51, 0xFFFFFF)       # clear colour (dark blue), z
    setup += bp(0x01, 0x666666) + bp(0x02, 0x666666) + bp(0x03, 0x666666) + bp(0x04, 0x666666)
    setup += bp(0x53, 0x595000) + bp(0x54, 0x000015)                               # copy filter 0,0,21,22,21,0,0
    setup += load_tlut(P('tlut4'), 0x380, 1) + load_tlut(P('tlut8'), 0x390, 16)
    setup += xf(0x0600, u32(0, 0, 0, 0xFFFFFFFF) + f32(1, 0, 0, 1, 0, 0, 3.0, 4.0, 2.0, 0, 0, -1))   # light 0: white, at (3,4,2) eye space

    scene = b''
    # ---- 3D part: floor with fog, lit textured cube, environment-mapped translucent cube
    near, far = 1.0, 60.0
    scene += persp(50, W / H, near, far)
    # floor: big quad, repeating checker, exponential fog to the clear colour
    scene += matidx(6) + vcd(pos=1, nrm=1, col0=1, tex0=1) + genmode(1, 1, 1, cull=0)
    scene += chan(0, matsrc=1) + texgens(1)
    scene += T(0, '565', wrap=1, linear=1) + tev_order(0, (0, 0, 1, 0))
    scene += tev_color(0, 'ZERO', 'TEXC', 'RASC', 'ZERO') + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA')
    scene += alpha_test() + zmode(1, 3, 1) + blend()
    scene += fog(2, 6.0, 40.0, near, far, 0x182038)
    # The floor is cut into 8 x 7 tiles, as games do: one single huge quad that crosses the near, far
    # and side clip planes all at once is dropped by Dolphin's Software renderer (our reference picture).
    fl = []
    for iz in range(7):
        for ix in range(8):
            for dx, dz in ((0, 0), (1, 0), (1, 1), (0, 1)):
                gx, gz = ix + dx, iz + dz
                fl.append(f32(-40 + 10 * gx, 0, -60 + 10 * gz) + f32(0, 1, 0) + bytes((200, 200, 200, 255)) + f32(2 * gx, 2 * gz))
    scene += prim(QUADS, 0, fl)
    scene += fog(0, 0, 0, 0, 0, 0)
    # cube 1: diffuse lit (light 0), vertex colours as material, RGBA8 texture modulated
    scene += matidx(0) + genmode(1, 1, 1, cull=2)
    scene += chan(0, matsrc=1, light=1, mask=1, ambsrc=0, diff=2, attn=1)
    scene += T(0, 'rgba8', linear=1) + tev_order(0, (0, 0, 1, 0))
    scene += tev_color(0, 'ZERO', 'TEXC', 'RASC', 'ZERO', scale=1) + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA')
    scene += prim(QUADS, 0, cube_verts(1.0))
    # cube 2: translucent, texture coordinates generated from normals (sphere-map style), konst alpha
    scene += matidx(3, tex=30) + genmode(1, 1, 2, cull=2)
    scene += chan(0, matsrc=0)
    scene += texgens(1, kinds=[1 << 2 | 1 << 7])        # input ABC1, source = normal, regular, matrix 30
    scene += xf(0x0078, f32(0.5, 0, 0, 0.5, 0, -0.5, 0, 0.5, 0, 0, 0, 1))   # tex matrix index 30
    scene += T(0, 'cmpr', linear=1) + tev_order(0, (0, 0, 1, 0))
    scene += tev_reg(1, 0, 0, 0, 0x90, konst=1) + bp(0xF6, 0 | 1 << 2 | 12 << 4 | 28 << 9 | 12 << 14 | 28 << 19)   # stage0/1 konst = K0 rgb, K0 a
    scene += tev_color(0, 'ZERO', 'ZERO', 'ZERO', 'TEXC') + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'KONST')
    scene += tev_color(1, 'CPREV', 'RASC', 'HALF', 'ZERO') + tev_alpha(1, 'ZERO', 'ZERO', 'ZERO', 'APREV')
    scene += zmode(1, 3, 0) + blend(1, src=4, dst=5)
    scene += prim(QUADS, 0, cube_verts(1.0))
    scene += bp(0xF6, 0 | 1 << 2) + zmode(1, 3, 1) + blend() + matidx(0)

    # ---- EFB copy of the 3D part into a texture (RGB565, half size) for the picture-in-picture quad
    scene += bp(0x49, 160 | 96 << 10) + bp(0x4A, 255 | 255 << 10) + bp(0x4B, COPYTEX >> 5) + bp(0x4D, 128 // 4)
    scene += bp(0x4E, 0x100) + bp(0x52, 8 << 3 | 1 << 9)

    # ---- 2D part
    scene += ortho(0, W, 0, H, 0, 1) + matidx(9) + zmode(0, 7, 0) + chan(0, matsrc=1)
    scene += vcd(pos=1, col0=1, tex0=1, tex1=1)
    replace = tev_color(0, 'ZERO', 'ZERO', 'ZERO', 'TEXC') + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'TEXA')
    scene += genmode(2, 1, 1) + texgens(2) + tev_order(0, (0, 0, 1, 0)) + replace
    # row 1: every texture format, nearest filtering, drawn 1:1 (56x56 on screen from 64x64 => slight minification avoided: use 64)
    names = ['i4', 'i8', 'ia4', 'ia8', '565', '5a3', 'rgba8', 'cmpr', 'ci4', 'ci8']
    scene += blend(1, src=4, dst=5)
    for i, n in enumerate(names):
        tl = (0x380, 2) if n == 'ci4' else (0x390, 1) if n == 'ci8' else None
        scene += T(0, n, tlut=tl) + prim(QUADS, 1, quad2(4 + i * 63, 4, 60, 60, uv1=(0, 0, 1, 1)))
    # row 2 (left column): TEV / blend / alpha-test experiments, each 72x72
    def cell(i): return (8 + (i % 2) * 80, 76 + (i // 2) * 80)
    # 0: mandelbrot (dynamic I8) colourised: lerp(C0, C1, tex)
    x, y = cell(0)
    scene += tex_setup(0, P('tex_mand'), MAND_W, MAND_W, 1, linear=0)
    scene += tev_reg(1, 10, 20, 90, 255) + tev_reg(2, 255, 230, 120, 255)
    scene += tev_color(0, 'C0', 'C1', 'TEXC', 'ZERO') + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA') + blend()
    scene += prim(QUADS, 1, quad2(x, y, 72, 72, uv1=(0, 0, 1, 1)))
    # 1: two textures: checker, with glyph blended on top by its alpha (2 stages, 2 texcoords)
    x, y = cell(1)
    scene += genmode(2, 1, 2) + T(0, '565') + T(1, '5a3', linear=1) + tev_order(0, (0, 0, 1, 0), (1, 1, 1, 0))
    scene += tev_color(0, 'ZERO', 'ZERO', 'ZERO', 'TEXC') + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA')
    scene += tev_color(1, 'CPREV', 'TEXC', 'TEXA', 'ZERO') + tev_alpha(1, 'ZERO', 'ZERO', 'ZERO', 'APREV')
    scene += prim(QUADS, 1, quad2(x, y, 72, 72, uv=(0, 0, 1, 1), uv1=(-0.25, -0.25, 1.25, 1.25)))
    scene += genmode(2, 1, 1) + tev_order(0, (0, 0, 1, 0))
    # 2: subtract with scale: (ras - tex) * 2, clamped
    x, y = cell(2)
    scene += T(0, 'stripes') + tev_color(0, 'TEXC', 'ZERO', 'ZERO', 'RASC', sub=1, scale=1) + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA')
    scene += prim(QUADS, 1, quad2(x, y, 72, 72, cols=[(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (255, 255, 255, 255)], uv1=(0, 0, 1, 1)))
    # 3: compare mode: tex.r > ras.r ? konst-ish colour : 0   (bias=3 selects compare; op/scale pick R8 GT)
    x, y = cell(3)
    scene += T(0, 'i8') + tev_reg(1, 255, 160, 0, 255)
    scene += tev_color(0, 'TEXC', 'RASC', 'C0', 'ZERO', bias=3, sub=0, scale=0) + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA')
    scene += prim(QUADS, 1, quad2(x, y, 72, 72, cols=[(60, 60, 60, 255), (200, 200, 200, 255), (200, 200, 200, 255), (60, 60, 60, 255)], uv1=(0, 0, 1, 1)))
    # 4: alpha test: keep pixels with texture alpha in a band (AND of two compares), no blending
    x, y = cell(4)
    scene += T(0, 'ia8', linear=0) + replace + alpha_test(c0=6, r0=1, logic=0, c1=7)
    scene += prim(QUADS, 1, quad2(x, y, 72, 72, uv1=(0, 0, 1, 1)))
    scene += T(0, '5a3', linear=0) + alpha_test(c0=4, r0=60, logic=0, c1=1, r1=200)
    scene += prim(QUADS, 1, quad2(x + 12, y + 12, 48, 48, uv1=(0, 0, 1, 1)))
    scene += alpha_test()
    # 5: blend modes over a grey ramp: additive, subtractive, multiply
    x, y = cell(5)
    passth = tev_color(0, 'ZERO', 'ZERO', 'ZERO', 'RASC') + tev_alpha(0, 'ZERO', 'ZERO', 'ZERO', 'RASA')
    scene += genmode(0, 1, 1) + tev_order(0, (0, 0, 0, 0)) + passth + vcd(pos=1, col0=1) + xf(0x103F, u32(0))
    ramp = [(30, 30, 30), (220, 220, 220), (220, 220, 220), (30, 30, 30)]
    def flat(x, y, w, h, cols): return [v2c(px, py, c) for (px, py), c in zip(((x, y), (x + w, y), (x + w, y + h), (x, y + h)), cols)]
    scene += prim(QUADS, 2, flat(x, y, 72, 72, ramp))
    scene += blend(1, src=1, dst=1) + prim(QUADS, 2, flat(x + 4, y + 4, 64, 18, [(200, 40, 40)] * 4))
    scene += blend(1, src=1, dst=1, sub=1) + prim(QUADS, 2, flat(x + 4, y + 27, 64, 18, [(40, 200, 40)] * 4))
    scene += blend(1, src=0, dst=2) + prim(QUADS, 2, flat(x + 4, y + 50, 64, 18, [(255, 128, 40)] * 4))
    scene += blend()
    # 6: destination alpha: write constant alpha 0x60 in a disc-ish area, then blend a colour by dst alpha
    x, y = cell(6)
    scene += prim(QUADS, 2, flat(x, y, 72, 72, [(20, 20, 60)] * 4))
    scene += bp(0x42, 0x60 | 1 << 8) + prim(QUADS, 2, flat(x + 12, y + 12, 48, 48, [(20, 20, 60)] * 4)) + bp(0x42, 0)
    scene += blend(1, src=6, dst=7) + prim(QUADS, 2, flat(x, y + 20, 72, 32, [(255, 255, 0)] * 4)) + blend()
    # 7: lines, points and a triangle fan / strip
    x, y = cell(7)
    scene += prim(QUADS, 2, flat(x, y, 72, 72, [(0, 0, 0)] * 4))
    scene += bp(0x22, 18 | 30 << 8)
    scene += prim(LINES, 2, [v2c(x + 4, y + 6, (255, 0, 0)), v2c(x + 66, y + 20, (255, 255, 0)), v2c(x + 6, y + 30, (0, 255, 255)), v2c(x + 30, y + 66, (0, 0, 255))])
    scene += prim(POINTS, 2, [v2c(x + 54, y + 36, (255, 255, 255)), v2c(x + 60, y + 60, (255, 0, 255))])
    scene += bp(0x22, 0x000606)
    fan = [v2c(x + 44, y + 50, (255, 255, 255))] + [v2c(int(x + 44 + 16 * math.cos(a * math.pi / 4)), int(y + 50 + 16 * math.sin(a * math.pi / 4)), ((a * 60) & 255, 255 - a * 30, 128)) for a in range(9)]
    scene += prim(TRIFAN, 2, fan)
    # 8: indirect texture: stripes warped by the bump map (one indirect stage)
    x, y = cell(8)
    scene += vcd(pos=1, col0=1, tex0=1, tex1=1) + genmode(2, 1, 1, nind=1) + texgens(2)
    scene += T(0, 'stripes', wrap=1) + T(1, 'bump', wrap=1, linear=1) + tev_order(0, (0, 0, 1, 0))
    scene += bp(0x27, 1 | 1 << 3)                                 # ind stage 0 uses texmap 1, texcoord 1
    scene += bp(0x25, 0)                                          # ind coord scale 1:1
    m = lambda v: int(v * 1024) & 0x7FF
    scene += bp(0x06, m(0.5) | m(0) << 11 | (1 & 3) << 22) + bp(0x07, m(0) | m(0.5) << 11 | ((1 >> 2) & 3) << 22) + bp(0x08, m(0) | m(0) << 11 | ((1 >> 4) & 3) << 22)
    scene += bp(0x10, 0 | 0 << 2 | 1 << 4 | 0 << 7 | 1 << 9)      # stage 0: ind stage 0, 8-bit, bias none... matrix 0, no wrap
    scene += replace + prim(QUADS, 1, quad2(x, y, 72, 72, uv=(0, 0, 1, 1), uv1=(0, 0, 1, 1)))
    scene += bp(0x10, 0) + genmode(2, 1, 1)
    # 9: picture-in-picture: the EFB copy made above (RGB565 128x128)
    x, y = cell(9)
    scene += tex_setup(0, COPYTEX, 128, 128, 4, linear=1) + replace + blend()
    scene += prim(QUADS, 1, quad2(x, y, 72, 72, uv1=(0, 0, 1, 1)))
    # cursor: follows the control stick (pos matrix index 12 is written by the CPU every frame)
    scene += matidx(12) + T(0, 'ia4', linear=1) + blend(1, src=4, dst=5)
    scene += tev_color(0, 'ZERO', 'TEXC', 'RASC', 'ZERO') + tev_alpha(0, 'ZERO', 'TEXA', 'RASA', 'ZERO')
    scene += prim(QUADS, 1, quad2(-20, -20, 40, 40, uv1=(0, 0, 1, 1)))
    scene += matidx(9) + blend()
    # ---- finish: copy EFB to XFB with clear
    # (the clear obeys the current write masks, like on hardware: depth and colour writes must be on)
    scene += zmode(1, 7, 1) + blend()
    scene += bp(0x49, 0) + bp(0x4A, (W - 1) | (H - 1) << 10) + bp(0x4B, XFB >> 5) + bp(0x4D, W * 2 // 32)
    scene += bp(0x4E, 0x100) + bp(0x52, 3 | 1 << 11 | 1 << 14)

    D.add('dl_setup', pad32(setup)); D.add('dl_scene', pad32(scene))
    call = lambda n, size: bytes([0x40]) + u32(D.sym[n] & 0x01FFFFFF, size)
    D.add('s_setup', call('dl_setup', len(pad32(setup))))
    D.add('s_scene', call('dl_scene', len(pad32(scene))) + bytes(64))
    D.add('s_bgA', bp(0x4F, 0x0000 | 0x60) + bp(0x50, 0x1830))       # clear colour while A is held
    D.add('s_cursor', bytes([0x10]) + struct.pack('>HH', 11, 12 * 4))  # XF header for pos matrix index 12

    # per-frame matrices: cube1 (matrix index 0), cube2 (index 3), floor (index 6)
    view = mat_mul(rot('x', 0.2), trans(0, -2.0, -8.0))
    frames = bytearray()
    for i in range(NFRAMES):
        t = i * 2 * math.pi / NFRAMES
        m1 = mat_mul(view, mat_mul(trans(1.5, 1.3, 0), mat_mul(rot('y', t), rot('x', 2 * t))))
        m2 = mat_mul(view, mat_mul(trans(3.2 + math.sin(t) * 0.5, 1.0 + 0.3 * math.cos(2 * t), 1.5), mat_mul(rot('z', -t), mat_mul(rot('y', 3 * t), scale(0.7)))))
        m3 = mat_mul(view, trans(0, -0.2, (i % 32) / 32 * 5.0))
        e = xf(0, m34(m1)) + xf(0x400, m33(m1)) + xf(12, m34(m2)) + xf(0x409, m33(m2)) + xf(24, m34(m3)) + xf(0x412, m33(m3))
        assert len(e) <= 512, len(e)
        frames += e + bytes(512 - len(e))
    D.add('frames', bytes(frames))
    # mandelbrot zoom table: x0, y0, step per entry
    mt = bytearray()
    for i in range(64):
        z = 1.4 * (0.5 + 0.5 * math.cos(i * 2 * math.pi / 64)) + 0.05
        cx, cy = -0.745, 0.113
        mt += f32(cx - z, cy - z, 2 * z / MAND_W, 4.0)
    D.add('mand_tab', bytes(mt))
    D.add('consts', f32(1.0, 0.0, 2.2, 320.0, 240.0) + struct.pack('>II', 0x43300000, 0x80000000))
    D.add('scratch', bytes(32))
    D.add('framecount', bytes(4))

    # ------------------------------------------------------------------ PowerPC program
    a = Asm(CODE)
    def mandelbrot(a, p, W_, maxit_shift, R, F):
        """R: 6 integer regs (tex, x, y, i, t, u), F: fp regs (cx, cy, zx, zy, t1, t2, t3, four, step, x0)"""
        tex_, x, y, it, t, u = R
        cx, cy, zx, zy, t1, t2, t3, four, step, x0 = F
        maxit = (256 >> maxit_shift) - 1
        a.li(y, 0)
        a.label(p + 'y'); a.li(x, 0); a.fmr(cx, x0)
        a.label(p + 'x'); a.fmr(zx, cx); a.fmr(zy, cy); a.li(it, maxit); a.mtspr(CTR, it)
        a.label(p + 'i')
        a.fmuls(t1, zx, zx); a.fmuls(t2, zy, zy); a.fadds(t3, t1, t2); a.fcmpu(t3, four); a.bgt(p + 'e')
        a.fmuls(zy, zx, zy); a.fadds(zy, zy, zy); a.fadds(zy, zy, cy); a.fsubs(zx, t1, t2); a.fadds(zx, zx, cx)
        a.bdnz(p + 'i')
        a.label(p + 'e')
        a.mfspr(it, CTR); a.slwi(it, it, maxit_shift)
        lg = int(math.log2(W_ // 8))
        a.srwi(t, y, 2); a.slwi(t, t, lg); a.srwi(u, x, 3); a.add(t, t, u); a.slwi(t, t, 5)
        a.andi_(u, y, 3); a.slwi(u, u, 3); a.add(t, t, u); a.andi_(u, x, 7); a.add(t, t, u)
        a.stbx(it, tex_, t)
        a.fadds(cx, cx, step); a.addi(x, x, 1); a.cmpwi(x, W_); a.blt(p + 'x')
        a.fadds(cy, cy, step); a.addi(y, y, 1); a.cmpwi(y, W_); a.blt(p + 'y')

    # entry ------------------------------------------------------------
    a.label('start')
    a.li32(31, 0xCC000000)
    hw = [  # (offset from 0xCC000000, size, value)
        (0x300C, 4, FIFO), (0x3010, 4, FIFO + FIFO_SIZE), (0x3014, 4, FIFO),
        (0x0020, 2, FIFO & 0xFFFF), (0x0022, 2, FIFO >> 16), (0x0024, 2, (FIFO + FIFO_SIZE - 4) & 0xFFFF), (0x0026, 2, (FIFO + FIFO_SIZE - 4) >> 16),
        (0x0028, 2, 0xC000), (0x002A, 2, FIFO >> 16), (0x002C, 2, 0x4000), (0x002E, 2, FIFO >> 16),
        (0x0030, 2, 0), (0x0032, 2, 0), (0x0034, 2, FIFO & 0xFFFF), (0x0036, 2, FIFO >> 16), (0x0038, 2, FIFO & 0xFFFF), (0x003A, 2, FIFO >> 16),
        (0x0004, 2, 3), (0x0002, 2, 0x0011),
        # video interface: NTSC 480i timings (public hardware documentation values)
        (0x2000, 2, 0x0F06), (0x2002, 2, 0x0001), (0x2004, 4, 0x476901AD), (0x2008, 4, 0x02EA5140),
        (0x200C, 4, 0x00030018), (0x2010, 4, 0x00020019), (0x2014, 4, 0x410C410C), (0x2018, 4, 0x40ED40ED),
        (0x201C, 4, XFB), (0x2024, 4, XFB + W * 2), (0x2048, 2, 0x2850), (0x204A, 2, 0x0100), (0x206C, 2, 0),
        (0x2030, 4, 0x110701AE), (0x2034, 4, 0x10010001),
        # serial interface: poll controller port 1
        (0x6400, 4, 0x00400300), (0x6430, 4, 0x00F70280), (0x6438, 4, 0x80000000),
        (0x3004, 4, 0x00000100),   # PI: unmask the VI interrupt
    ]
    for off, size, val in hw:
        a.li32(3, val)
        base = 31
        if off >= 0x8000: raise ValueError
        (a.stw if size == 4 else a.sth)(3, off, base)
    # handler-owned registers (r14..r31, f14..f31): set up once
    a.li32(22, 0xCC008000)                 # GX FIFO write port
    a.li(25, 0)                            # frame counter
    a.li32(19, D.sym['scratch']); a.li32(18, D.sym['consts'])
    a.mfmsr(3); a.ori(3, 3, 0x8000); a.mtmsr(3)      # enable external interrupts
    if not bench:
        a.label('idle'); a.b('idle')
    else:
        a.li32(3, D.sym['tex_mand']); a.li32(10, D.sym['mand_tab']); a.li32(11, D.sym['framecount'])
        a.label('bench')
        a.lwz(4, 0, 11); a.andi_(4, 4, 63); a.slwi(4, 4, 4); a.add(4, 4, 10)
        a.lfs(9, 0, 4); a.lfs(1, 4, 4); a.lfs(8, 8, 4); a.lfs(7, 12, 4)
        mandelbrot(a, 'M', MAND_W, 2, (3, 5, 6, 7, 8, 9), (0, 1, 2, 3, 4, 5, 6, 7, 8, 9))
        a.b('bench')

    # send(r20 = pointer, r21 = byte count) -> GX FIFO. Clobbers r23, CTR.
    a.label('send')
    a.mtspr(CTR, 21)
    a.label('send1'); a.lbz(23, 0, 20); a.addi(20, 20, 1); a.stb(23, 0, 22); a.bdnz('send1'); a.blr()

    # frame handler (virtual mode, interrupts off) ------------------------
    a.label('frame')
    a.mfcr(28); a.mfspr(27, LR); a.mfspr(26, CTR)
    a.li32(31, 0xCC000000)
    a.li32(23, 0x110701AE); a.stw(23, 0x2030, 31); a.li32(23, 0x10010001); a.stw(23, 0x2034, 31)   # acknowledge
    a.addi(25, 25, 1); a.li32(20, D.sym['framecount']); a.stw(25, 0, 20)
    def send(sym, n=None): a.li32(20, D.sym[sym]); a.li(21, n); a.bl('send')
    send('s_setup', 9)
    # per-frame matrices
    a.andi_(20, 25, NFRAMES - 1); a.slwi(20, 20, 9); a.li32(21, D.sym["frames"]); a.add(20, 20, 21); a.li(21, 512); a.bl('send')
    # controller: r24 = buttons<<16 | stickX<<8 | stickY
    a.lwz(24, 0x6404, 31)
    a.srwi(23, 24, 24); a.andi_(23, 23, 1); a.beq('noA')         # A button = 0x0100 in the button word
    send('s_bgA', 10)
    a.label('noA')
    # cursor matrix from the stick: [1 0 0 tx; 0 1 0 ty; 0 0 1 0], tx = 320 + (sx-128)*2.2, ty = 240 - (sy-128)*2.2
    send('s_cursor', 5)
    def int2float(fr, r):       # signed int in r -> fr (classic 0x43300000 trick)
        a.xoris(r, r, 0x8000); a.stw(r, 4, 19); a.lis(23, 0x4330); a.stw(23, 0, 19); a.lfd(fr, 0, 19); a.lfd(31, 20, 18); a.fsub(fr, fr, 31)
    a.srwi(21, 24, 8); a.andi_(21, 21, 255); a.addi(21, 21, -128); int2float(14, 21)
    a.andi_(21, 24, 255); a.addi(21, 21, -128); int2float(15, 21)
    a.lfs(16, 0, 18); a.lfs(17, 4, 18); a.lfs(18, 8, 18); a.lfs(19, 12, 18); a.lfs(20, 16, 18)   # 1, 0, 2.2, 320, 240
    a.fmuls(14, 14, 18); a.fadds(14, 14, 19); a.fmuls(15, 15, 18); a.fsubs(15, 20, 15)
    for fr in (16, 17, 17, 14, 17, 16, 17, 15, 17, 17, 16, 17): a.stfs(fr, 0, 22)
    if not bench:
        # demo: recompute a small part of the work each frame: full 64x64 Mandelbrot at 31 iterations
        a.li32(14, D.sym['tex_mand']); a.li32(15, D.sym['mand_tab'])
        a.andi_(16, 25, 63); a.slwi(16, 16, 4); a.add(15, 15, 16)
        a.lfs(23, 0, 15); a.lfs(15, 4, 15); a.lfs(22, 8, 15); a.lfs(21, 12, 15)
        mandelbrot(a, 'H', MAND_W, 3, (14, 15, 16, 17, 20, 21), (14, 15, 16, 17, 18, 19, 20, 21, 22, 23))
    send('s_scene', 9 + 64)
    a.mtcr(28); a.mtspr(LR, 27); a.mtspr(CTR, 26)
    a.mtspr(SRR0, 29); a.mtspr(SRR1, 30); a.rfi()

    # exception vector stub at 0x500 (runs in real mode): hop to 'frame' with translation on
    v = Asm(0x80000500)
    v.mfspr(29, SRR0); v.mfspr(30, SRR1)
    v.li32(31, a.labels['frame']); v.mtspr(SRR0, 31); v.li32(31, 0x00002032); v.mtspr(SRR1, 31); v.rfi()

    return dol([(0x80000500, v.bytes()), (CODE, a.bytes())], [(DATA, bytes(D.buf))], a.labels['start'])

def dol(texts, datas, entry):
    hdr = bytearray(0x100); body = bytearray(); off = 0x100
    for kind, secs, base_i in (('t', texts, 0), ('d', datas, 7)):
        for i, (addr, b) in enumerate(secs):
            b = pad32(b)
            struct.pack_into('>I', hdr, 4 * (base_i + i), off)
            struct.pack_into('>I', hdr, 0x48 + 4 * (base_i + i), addr)
            struct.pack_into('>I', hdr, 0x90 + 4 * (base_i + i), len(b))
            body += b; off += len(b)
    struct.pack_into('>III', hdr, 0xD8, 0, 0, entry)
    return bytes(hdr) + bytes(body)

if __name__ == '__main__':
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'testrom')
    os.makedirs(out, exist_ok=True)
    for name, bench in (('gxtest.dol', False), ('gxbench.dol', True)):
        b = build(bench)
        open(os.path.join(out, name), 'wb').write(b)
        print(name, len(b), 'bytes')
