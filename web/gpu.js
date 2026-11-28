// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: the WebGPU renderer. It replays the command ring written by src/WebGPUBackend.cpp
// (Dolphin's video code running in WebAssembly) and does all drawing with WebGPU.
import * as S from './shared.js';
import { gxShader, CLEAR_SHADER, copyShader, BLIT_SHADER } from './shaders.js';

// Opcodes: keep in sync with src/WebGPUBackend.cpp.
const OP = { INIT: 1, TEX_CREATE: 2, TEX_LOAD: 3, TEX_DESTROY: 4, TEX_COPY: 5, VS_CONST: 6, PS_CONST: 7, DRAW: 8,
  VIEWPORT: 9, SCISSOR: 10, CLEAR: 11, EFB_COPY: 12, PRESENT: 13, WRAP: 0xFFFFFFFF };

const VS_SIZE = 4112, VS_SLOT = 4352, VS_BIND = 4144;   // Dolphin's block + our 32-byte trailer
const PS_SIZE = 1536, PS_SLOT = 1536;
const UNIFORM_CHUNK = 2 * 1024 * 1024, VERTEX_CHUNK = 4 * 1024 * 1024, INDEX_CHUNK = 1024 * 1024;

const SRC_FACTOR = ['zero', 'one', 'dst', 'one-minus-dst', 'src-alpha', 'one-minus-src-alpha', 'dst-alpha', 'one-minus-dst-alpha'];
const DST_FACTOR = ['zero', 'one', 'src', 'one-minus-src', 'src-alpha', 'one-minus-src-alpha', 'dst-alpha', 'one-minus-dst-alpha'];
// The depth buffer stores 1 - depth (1 = near), so the GameCube's comparisons are mirrored.
const DEPTH_FUNC = ['never', 'greater', 'equal', 'greater-equal', 'less', 'not-equal', 'less-equal', 'always'];
const TOPOLOGY = ['point-list', 'line-list', 'triangle-list', 'triangle-strip'];
// Blending that stands in for logic ops (same table as Dolphin's BlendingState::ApproximateLogicOpWithBlending):
// [blend_enable, subtract, src factor, dst factor]
const LOGIC_APPROX = [[0, 0, 1, 0], [1, 0, 2, 0], [1, 1, 1, 3], [0, 0, 1, 0], [1, 1, 2, 1], [1, 0, 0, 1], [1, 0, 3, 3], [1, 0, 3, 1],
  [1, 0, 3, 3], [1, 0, 3, 0], [1, 0, 3, 0], [1, 0, 1, 7], [0, 0, 1, 0], [1, 0, 3, 1], [1, 0, 3, 3], [0, 0, 1, 0]];

let gpuPromise = null;
// Asks the browser for a WebGPU device once; all emulator instances on the page share it.
export function initGPU() {
  if (gpuPromise) return gpuPromise;
  gpuPromise = (async () => {
    if (!navigator.gpu) throw new Error('This browser has no WebGPU (navigator.gpu is missing).');
    const adapter = await navigator.gpu.requestAdapter({ powerPreference: 'high-performance' });
    if (!adapter) throw new Error('WebGPU is present but no graphics adapter was offered.');
    const features = [];
    if (adapter.features.has('dual-source-blending')) features.push('dual-source-blending');
    const device = await adapter.requestDevice({ requiredFeatures: features });
    const info = adapter.info || {};
    return { adapter, device, dualSrc: features.includes('dual-source-blending'),
      info: { vendor: info.vendor || '', architecture: info.architecture || '', device: info.device || '', description: info.description || '',
        isFallbackAdapter: !!(info.isFallbackAdapter ?? adapter.isFallbackAdapter) } };
  })();
  return gpuPromise;
}

class Chunks {   // bump allocator over reusable GPU buffers; everything is released at each submit
  constructor(device, size, usage, onNew) { this.device = device; this.size = size; this.usage = usage; this.onNew = onNew; this.list = []; this.cur = 0; this.off = 0; }
  alloc(bytes, align) {
    let off = Math.ceil(this.off / align) * align;
    if (!this.list.length || off + bytes > this.size) {
      if (this.list.length && this.cur + 1 < this.list.length) this.cur++;
      else { const buffer = this.device.createBuffer({ size: Math.max(this.size, bytes), usage: this.usage }); const c = { buffer }; if (this.onNew) this.onNew(c); this.list.push(c); this.cur = this.list.length - 1; }
      off = 0;
    }
    this.off = off + bytes;
    return { chunk: this.list[this.cur], offset: off };
  }
  reset() { this.cur = 0; this.off = 0; }
}

export class GpuRenderer {
  constructor(gpu, canvas, heap, shared, log) {
    this.gpu = gpu; this.device = gpu.device; this.canvas = canvas; this.log = log || (() => {});
    this.u32 = new Uint32Array(heap); this.i32 = new Int32Array(heap); this.f32 = new Float32Array(heap); this.u8 = new Uint8Array(heap);
    this.shared = shared;
    this.ctx = canvas.getContext('webgpu');
    this.format = navigator.gpu.getPreferredCanvasFormat();
    this.ctx.configure({ device: this.device, format: this.format, alphaMode: 'opaque' });
    this.stats = { draws: 0, frames: 0, pipelines: 0, textures: 0, errors: 0, drawsLast: 0 };
    this.sabOk = true;
    this.device.addEventListener('uncapturederror', (e) => { this.stats.errors++; if (this.stats.errors <= 12) this.log('WebGPU error: ' + e.error.message.slice(0, 600)); });

    const d = this.device;
    this.textures = new Map();
    this.samplers = new Map();
    this.pipelines = new Map();
    this.texGroups = new Map();
    this.modules = new Map();
    this.vsData = new Uint8Array(VS_SLOT); this.vsF32 = new Float32Array(this.vsData.buffer);
    this.psData = new Uint8Array(PS_SLOT);
    this.vsDirty = this.psDirty = true;
    this.viewport = [0, 0, 640, 528, 0, 1];
    this.scissor = [0, 0, 640, 528];
    this.efbW = 0; this.efbH = 0; this.scale = 1;
    this.encoder = null; this.pass = null; this.serial = 1;

    this.gxLayout0 = d.createBindGroupLayout({ entries: [
      { binding: 0, visibility: GPUShaderStage.VERTEX, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: VS_BIND } },
      { binding: 1, visibility: GPUShaderStage.FRAGMENT, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: PS_SIZE } }] });
    const e1 = [];
    for (let i = 0; i < 8; i++) e1.push({ binding: i, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'float' } });
    for (let i = 0; i < 8; i++) e1.push({ binding: 8 + i, visibility: GPUShaderStage.FRAGMENT, sampler: { type: 'filtering' } });
    this.gxLayout1 = d.createBindGroupLayout({ entries: e1 });
    this.gxPipelineLayout = d.createPipelineLayout({ bindGroupLayouts: [this.gxLayout0, this.gxLayout1] });
    const ub = (size) => ({ binding: 0, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: size } });
    this.clearLayout = d.createBindGroupLayout({ entries: [ub(32)] });
    this.copyLayout = d.createBindGroupLayout({ entries: [ub(64), { binding: 1, visibility: GPUShaderStage.FRAGMENT, sampler: { type: 'filtering' } }, { binding: 2, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'float' } }] });
    this.copyDepthLayout = d.createBindGroupLayout({ entries: [ub(64), { binding: 2, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'depth' } }] });
    this.blitLayout = d.createBindGroupLayout({ entries: [ub(16), { binding: 1, visibility: GPUShaderStage.FRAGMENT, sampler: { type: 'filtering' } }, { binding: 2, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'float' } }] });

    this.uniforms = new Chunks(d, UNIFORM_CHUNK, GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST, (c) => {
      c.gx = d.createBindGroup({ layout: this.gxLayout0, entries: [{ binding: 0, resource: { buffer: c.buffer, size: VS_BIND } }, { binding: 1, resource: { buffer: c.buffer, size: PS_SIZE } }] });
      c.clear = d.createBindGroup({ layout: this.clearLayout, entries: [{ binding: 0, resource: { buffer: c.buffer, size: 32 } }] });
    });
    this.vertices = new Chunks(d, VERTEX_CHUNK, GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST);
    this.indices = new Chunks(d, INDEX_CHUNK, GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST);
    this.zeroBuffer = d.createBuffer({ size: 64, usage: GPUBufferUsage.VERTEX });
    this.dummy = d.createTexture({ size: [1, 1], format: 'rgba8unorm', usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
    d.queue.writeTexture({ texture: this.dummy }, new Uint8Array([255, 255, 255, 255]), {}, [1, 1]);
    this.dummyView = this.dummy.createView();
    this.linear = d.createSampler({ magFilter: 'linear', minFilter: 'linear' });
    this.nearest = d.createSampler({});
    this.clearPipelines = new Map(); this.copyPipelines = new Map(); this.blitPipelines = new Map();
    this.scratch = new Uint8Array(256); this.scratchF = new Float32Array(this.scratch.buffer); this.scratchU = new Uint32Array(this.scratch.buffer);
    this.onPresent = null;
    this.running = true;
    this.armWait();
  }

  destroy() { this.running = false; try { this.ctx.unconfigure(); } catch (e) { /* ignore */ } }

  // ---------------------------------------------------------------- draining the ring
  armWait() {   // wake up as soon as the core writes something, without waiting for the next animation frame
    if (!this.running || !Atomics.waitAsync) return;
    const idx = (this.shared + S.CMD_W) >> 2;
    const res = Atomics.waitAsync(this.i32, idx, Atomics.load(this.i32, idx), 250);
    const go = () => { if (this.running) { this.drain(8); setTimeout(() => this.armWait(), 0); } };
    if (res.async) res.value.then(go); else setTimeout(go, 0);
  }
  frame() { this.drain(12); }
  drain(budgetMs) {
    const u32 = this.u32, sh = this.shared >> 2;
    const base = u32[sh + (S.CMD_PTR >> 2)] >> 2;
    if (!base) return;
    const t0 = performance.now();
    let r = Atomics.load(u32, sh + (S.CMD_R >> 2)), n = 0;
    for (;;) {
      const w = Atomics.load(u32, sh + (S.CMD_W >> 2));
      if (r === w) break;
      const op = u32[base + r];
      if (op === OP.WRAP) { r = 0; Atomics.store(u32, sh + (S.CMD_R >> 2), r); continue; }
      const len = u32[base + r + 1];
      try { this.exec(op, base + r + 2); } catch (e) { this.stats.errors++; if (this.stats.errors <= 12) this.log('renderer error in op ' + op + ': ' + (e.stack || e)); }
      r += len;
      Atomics.store(u32, sh + (S.CMD_R >> 2), r);
      if ((++n & 31) === 0) { Atomics.notify(this.i32, sh + (S.CMD_R >> 2)); if (performance.now() - t0 > budgetMs) break; }
    }
    Atomics.notify(this.i32, sh + (S.CMD_R >> 2));
  }

  // ---------------------------------------------------------------- helpers
  write(buffer, offset, ptr, size) {   // copy `size` bytes at byte address `ptr` of the WASM heap into a GPU buffer
    size = (size + 3) & ~3;
    if (this.sabOk) { try { this.device.queue.writeBuffer(buffer, offset, this.u8, ptr, size); return; } catch (e) { this.sabOk = false; } }
    this.device.queue.writeBuffer(buffer, offset, this.u8.slice(ptr, ptr + size));
  }
  ensureEfb() {
    if (this.efbColor) return;
    const d = this.device, size = [this.efbW || 640, this.efbH || 528];
    this.efbW = size[0]; this.efbH = size[1];
    this.efbColor = d.createTexture({ size, format: 'rgba8unorm', usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC });
    this.efbDepth = d.createTexture({ size, format: 'depth32float', usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING });
    this.efbColorView = this.efbColor.createView(); this.efbDepthView = this.efbDepth.createView();
    this.efbFresh = true;
  }
  enc() { if (!this.encoder) this.encoder = this.device.createCommandEncoder(); return this.encoder; }
  endPass() { if (this.pass) { this.pass.end(); this.pass = null; } }
  efbPass() {
    if (this.pass) return this.pass;
    this.ensureEfb();
    const load = this.efbFresh ? 'clear' : 'load'; this.efbFresh = false;
    this.pass = this.enc().beginRenderPass({
      colorAttachments: [{ view: this.efbColorView, loadOp: load, storeOp: 'store', clearValue: [0, 0, 0, 0] }],
      depthStencilAttachment: { view: this.efbDepthView, depthLoadOp: load, depthStoreOp: 'store', depthClearValue: 0 } });
    this.passPipeline = null; this.passScissor = null; this.passTexKey = null;
    return this.pass;
  }
  flush() {   // send everything recorded so far to the GPU
    this.endPass();
    if (this.encoder) { this.device.queue.submit([this.encoder.finish()]); this.encoder = null; }
    this.uniforms.reset(); this.vertices.reset(); this.indices.reset();
    this.vsDirty = this.psDirty = true;
    this.serial++;
  }
  tex(id) {   // GPU texture for a Dolphin texture id, created on first use
    const t = this.textures.get(id);
    if (!t) return null;
    if (!t.gpu) {
      if (t.format !== 0) return null;   // only RGBA8 textures are ever sampled or written
      t.gpu = this.device.createTexture({ size: [t.w, t.h], format: 'rgba8unorm', mipLevelCount: t.levels,
        usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC | GPUTextureUsage.RENDER_ATTACHMENT });
      t.view = t.gpu.createView(); t.gen = ++this.stats.textures;
    }
    return t;
  }
  sampler(tm0, tm1) {
    const key = (tm0 & 0x7f) + ':' + (tm1 & 0xffff);
    let s = this.samplers.get(key);
    if (!s) {
      const wrap = ['clamp-to-edge', 'repeat', 'mirror-repeat', 'clamp-to-edge'];
      s = this.device.createSampler({ minFilter: tm0 & 1 ? 'linear' : 'nearest', magFilter: tm0 & 2 ? 'linear' : 'nearest', mipmapFilter: tm0 & 4 ? 'linear' : 'nearest',
        addressModeU: wrap[(tm0 >> 3) & 3], addressModeV: wrap[(tm0 >> 5) & 3], lodMinClamp: (tm1 & 0xff) / 16, lodMaxClamp: Math.max((tm1 & 0xff) / 16, ((tm1 >> 8) & 0xff) / 16) });
      this.samplers.set(key, s);
    }
    return s;
  }
  module(dualSrc, pixelDepth) {
    const key = (dualSrc ? 2 : 0) | (pixelDepth ? 1 : 0);
    let m = this.modules.get(key);
    if (!m) {
      m = this.device.createShaderModule({ code: gxShader({ dualSrc, pixelDepth }) });
      m.getCompilationInfo().then((info) => { for (const msg of info.messages) if (msg.type === 'error') this.log(`WGSL error (line ${msg.lineNum}): ${msg.message}`); });
      this.modules.set(key, m);
    }
    return m;
  }
  uniform(bytes) {   // puts this.scratch[0..bytes) into a uniform slot, returns { chunk, offset }
    const a = this.uniforms.alloc(256, 256);
    this.device.queue.writeBuffer(a.chunk.buffer, a.offset, this.scratch, 0, bytes);
    return a;
  }

  // ---------------------------------------------------------------- commands
  exec(op, p) {
    const u32 = this.u32, i32 = this.i32, f32 = this.f32;
    switch (op) {
      case OP.INIT: {
        this.flush();
        this.efbW = u32[p]; this.efbH = u32[p + 1]; this.scale = u32[p + 2] || 1;
        if (u32[p + 3] !== VS_SIZE || u32[p + 4] !== PS_SIZE) this.log(`constant block size mismatch: vs ${u32[p + 3]} (want ${VS_SIZE}), ps ${u32[p + 4]} (want ${PS_SIZE})`);
        this.efbColor = null; this.ensureEfb();
        this.log(`WebGPU renderer started: internal picture ${this.efbW}x${this.efbH} (${this.scale}x)`);
        break;
      }
      case OP.TEX_CREATE: this.textures.set(u32[p], { w: u32[p + 1], h: u32[p + 2], levels: u32[p + 3], format: u32[p + 4], flags: u32[p + 5], gpu: null, used: 0 }); break;
      case OP.TEX_DESTROY: {
        const t = this.textures.get(u32[p]);
        if (t) { if (t.gpu) { if (t.used === this.serial) this.flush(); t.gpu.destroy(); } this.textures.delete(u32[p]); }
        break;
      }
      case OP.TEX_LOAD: {
        const t = this.tex(u32[p]); if (!t) break;
        const level = u32[p + 1], w = u32[p + 2], rows = u32[p + 3], rowLen = u32[p + 4], y = u32[p + 5], size = u32[p + 6];
        if (level >= t.levels || w > Math.max(1, t.w >> level) || y + rows > Math.max(1, t.h >> level)) break;
        if (t.used === this.serial) this.flush();   // earlier draws in this batch must see the old contents
        const dst = { texture: t.gpu, mipLevel: level, origin: [0, y] }, layout = { offset: (p + 7) * 4, bytesPerRow: rowLen * 4, rowsPerImage: rows };
        if (this.sabOk) { try { this.device.queue.writeTexture(dst, this.u8, layout, [w, rows]); break; } catch (e) { this.sabOk = false; } }
        this.device.queue.writeTexture(dst, this.u8.slice((p + 7) * 4, (p + 7) * 4 + size), { bytesPerRow: rowLen * 4, rowsPerImage: rows }, [w, rows]);
        break;
      }
      case OP.TEX_COPY: {
        const dst = this.tex(u32[p]), src = this.tex(u32[p + 1]); if (!dst || !src || dst === src) break;
        const sx = i32[p + 2], sy = i32[p + 3], sw = i32[p + 4], sh = i32[p + 5], sl = u32[p + 6], dx = i32[p + 7], dy = i32[p + 8], dw = i32[p + 9], dh = i32[p + 10], dl = u32[p + 11];
        this.endPass();
        if (sw === dw && sh === dh) {
          this.enc().copyTextureToTexture({ texture: src.gpu, mipLevel: sl, origin: [sx, sy] }, { texture: dst.gpu, mipLevel: dl, origin: [dx, dy] }, [sw, sh]);
        } else {
          this.blit(src, [sx / src.w, sy / src.h, (sx + sw) / src.w, (sy + sh) / src.h], dst.gpu.createView({ baseMipLevel: dl, mipLevelCount: 1 }), 'rgba8unorm', [dx, dy, dw, dh], true);
        }
        src.used = dst.used = this.serial;
        break;
      }
      case OP.VS_CONST: this.vsData.set(this.u8.subarray((p + 1) * 4, (p + 1) * 4 + Math.min(u32[p], VS_SIZE))); this.vsDirty = true; break;
      case OP.PS_CONST: this.psData.set(this.u8.subarray((p + 1) * 4, (p + 1) * 4 + Math.min(u32[p], PS_SIZE))); this.psDirty = true; break;
      case OP.VIEWPORT: for (let i = 0; i < 6; i++) this.viewport[i] = f32[p + i]; this.vsDirty = true; break;
      case OP.SCISSOR: for (let i = 0; i < 4; i++) this.scissor[i] = i32[p + i]; break;
      case OP.DRAW: this.draw(p); break;
      case OP.CLEAR: this.clear(p); break;
      case OP.EFB_COPY: this.efbCopy(p); break;
      case OP.PRESENT: this.present(p); break;
      default: this.log('unknown renderer command ' + op);
    }
  }

  clippedScissor(l, t, r, b) {
    l = Math.max(0, Math.min(this.efbW, l)); r = Math.max(0, Math.min(this.efbW, r));
    t = Math.max(0, Math.min(this.efbH, t)); b = Math.max(0, Math.min(this.efbH, b));
    return r > l && b > t ? [l, t, r - l, b - t] : null;
  }

  draw(p) {
    const u32 = this.u32;
    const prim = u32[p], rs = u32[p + 1], ds = u32[p + 2], pixelDepth = u32[p + 4] !== 0, stride = u32[p + 5], nverts = u32[p + 6], nidx = u32[p + 7];
    let bs = u32[p + 3];
    const attrs = p + 9, texIds = p + 24, tm0 = p + 32, tm1 = p + 40, vptr = (p + 48) * 4, vbytes = nverts * stride, iptr = vptr + ((vbytes + 3) & ~3);
    const cull = rs & 3;
    const sc = this.clippedScissor(this.scissor[0], this.scissor[1], this.scissor[2], this.scissor[3]);
    if (cull === 3 || !sc || !stride) return;

    // ---- pipeline (cached by everything that needs a different one)
    let key = prim + ':' + rs + ':' + ds + ':' + bs + ':' + (pixelDepth ? 1 : 0) + ':' + stride;
    for (let i = 0; i < 15; i++) key += ':' + u32[attrs + i];
    let pipeline = this.pipelines.get(key);
    if (!pipeline) { pipeline = this.makePipeline(prim, cull, ds, bs, pixelDepth, stride, attrs); this.pipelines.set(key, pipeline); this.stats.pipelines++; }

    const pass = this.efbPass();
    // ---- uniforms
    if (this.vsDirty || !this.vsSlot) {
      const [x, y, w, h, near, far] = this.viewport, W = this.efbW, H = this.efbH, f = this.vsF32, o = VS_SIZE >> 2;
      f[o] = w / W; f[o + 1] = h / H; f[o + 2] = (2 * x + w) / W - 1; f[o + 3] = 1 - (2 * y + h) / H;
      f[o + 4] = near; f[o + 5] = far - near;
      this.vsSlot = this.uniforms.alloc(VS_SLOT + PS_SLOT, 256);
      this.device.queue.writeBuffer(this.vsSlot.chunk.buffer, this.vsSlot.offset, this.vsData, 0, VS_BIND);
      this.device.queue.writeBuffer(this.vsSlot.chunk.buffer, this.vsSlot.offset + VS_SLOT, this.psData, 0, PS_SIZE);
      this.vsDirty = this.psDirty = false;
    } else if (this.psDirty) {
      // keep both blocks in the same buffer: re-upload the pair
      const old = this.vsSlot;
      this.vsSlot = this.uniforms.alloc(VS_SLOT + PS_SLOT, 256);
      this.device.queue.writeBuffer(this.vsSlot.chunk.buffer, this.vsSlot.offset, this.vsData, 0, VS_BIND);
      this.device.queue.writeBuffer(this.vsSlot.chunk.buffer, this.vsSlot.offset + VS_SLOT, this.psData, 0, PS_SIZE);
      this.psDirty = false; void old;
    }
    // ---- textures
    let tkey = '';
    const views = [], samps = [];
    for (let i = 0; i < 8; i++) {
      const t = (u32[p + 8] >> i) & 1 ? this.tex(u32[texIds + i]) : null;
      if (t) { t.used = this.serial; views.push(t.view); samps.push(this.sampler(u32[tm0 + i], u32[tm1 + i])); tkey += t.gen + '.' + (u32[tm0 + i] & 0x7f) + '.' + (u32[tm1 + i] & 0xffff) + ','; }
      else { views.push(this.dummyView); samps.push(this.nearest); tkey += '0,'; }
    }
    let tg = this.texGroups.get(tkey);
    if (!tg) {
      if (this.texGroups.size > 4000) this.texGroups.clear();
      const entries = [];
      for (let i = 0; i < 8; i++) { entries.push({ binding: i, resource: views[i] }); entries.push({ binding: 8 + i, resource: samps[i] }); }
      tg = this.device.createBindGroup({ layout: this.gxLayout1, entries });
      this.texGroups.set(tkey, tg);
    }
    // ---- geometry
    const va = this.vertices.alloc((vbytes + 3) & ~3, 4), ia = this.indices.alloc((nidx * 2 + 3) & ~3, 4);
    this.write(va.chunk.buffer, va.offset, vptr, vbytes);
    this.write(ia.chunk.buffer, ia.offset, iptr, nidx * 2);

    if (this.passPipeline !== pipeline) { pass.setPipeline(pipeline); this.passPipeline = pipeline; }
    pass.setBindGroup(0, this.vsSlot.chunk.gx, [this.vsSlot.offset, this.vsSlot.offset + VS_SLOT]);
    pass.setBindGroup(1, tg);
    pass.setScissorRect(sc[0], sc[1], sc[2], sc[3]);
    pass.setVertexBuffer(0, va.chunk.buffer, va.offset, (vbytes + 3) & ~3);
    pass.setVertexBuffer(1, this.zeroBuffer);
    pass.setIndexBuffer(ia.chunk.buffer, 'uint16', ia.offset, (nidx * 2 + 3) & ~3);
    pass.drawIndexed(nidx);
    this.stats.draws++;
  }

  makePipeline(prim, cull, ds, bs, pixelDepth, stride, attrs) {
    const u32 = this.u32, dual = this.gpu.dualSrc;
    // vertex layout: enabled attributes come from the emulator's vertex buffer, missing ones read zeros
    const a0 = [], a1 = [];
    for (let i = 0; i < 15; i++) {
      const a = u32[attrs + i], enable = a & 1, integer = a & 2, type = (a >> 4) & 15, comps = (a >> 8) & 15, offset = a >>> 16;
      const isInt = i === 1;   // location 1 (position matrix index) is the only integer input
      if (enable) {
        let format;
        if (type >= 4) format = ['float32', 'float32x2', 'float32x3', 'float32x4'][comps - 1];
        else if (type === 0 && comps === 4) format = integer ? 'uint8x4' : 'unorm8x4';
        if (format && (isInt === (format === 'uint8x4'))) { a0.push({ shaderLocation: i, offset, format }); continue; }
        this.log(`vertex attribute ${i}: unsupported format (type ${type}, ${comps} components)`);
      }
      a1.push({ shaderLocation: i, offset: 0, format: isInt ? 'uint8x4' : 'float32x4' });
    }
    // blending
    let blendEnable = bs & 1, logic = (bs >> 1) & 1, colorUpdate = (bs >> 3) & 1, alphaUpdate = (bs >> 4) & 1, subtract = (bs >> 5) & 1, subtractA = (bs >> 6) & 1,
      useDual = (bs >> 7) & 1, dstF = (bs >> 8) & 7, srcF = (bs >> 11) & 7, dstFA = (bs >> 14) & 7, srcFA = (bs >> 17) & 7;
    if (logic) {
      const ap = LOGIC_APPROX[(bs >> 20) & 15]; useDual = 0;
      if (ap[0]) { blendEnable = 1; subtract = subtractA = ap[1]; srcF = srcFA = ap[2]; dstF = dstFA = ap[3]; }
    }
    const sf = (f) => (dual && useDual && f === 4 ? 'src1-alpha' : dual && useDual && f === 5 ? 'one-minus-src1-alpha' : SRC_FACTOR[f]);
    const df = (f) => (dual && useDual && f === 4 ? 'src1-alpha' : dual && useDual && f === 5 ? 'one-minus-src1-alpha' : DST_FACTOR[f]);
    const target = { format: 'rgba8unorm', writeMask: (colorUpdate ? 7 : 0) | (alphaUpdate ? 8 : 0) };
    if (blendEnable) target.blend = { color: { operation: subtract ? 'reverse-subtract' : 'add', srcFactor: sf(srcF), dstFactor: df(dstF) },
      alpha: { operation: subtractA ? 'reverse-subtract' : 'add', srcFactor: sf(srcFA), dstFactor: df(dstFA) } };
    const testEnable = ds & 1, zUpdate = (ds >> 1) & 1, func = (ds >> 2) & 7;
    const module = this.module(dual, pixelDepth);
    const topology = TOPOLOGY[prim] || 'triangle-list';
    return this.device.createRenderPipeline({
      layout: this.gxPipelineLayout,
      vertex: { module, entryPoint: 'vmain', buffers: [{ arrayStride: stride, attributes: a0 }, { arrayStride: 16, stepMode: 'instance', attributes: a1 }] },
      fragment: { module, entryPoint: 'fmain', targets: [target] },
      primitive: { topology, frontFace: 'cw', cullMode: prim >= 2 ? ['none', 'back', 'front', 'none'][cull] : 'none' },
      depthStencil: { format: 'depth32float', depthWriteEnabled: !!(testEnable && zUpdate), depthCompare: testEnable ? DEPTH_FUNC[func] : 'always' },
    });
  }

  clear(p) {
    const u32 = this.u32, i32 = this.i32;
    const sc = this.clippedScissor(i32[p], i32[p + 1], i32[p + 2], i32[p + 3]); if (!sc) return;
    const colorEn = u32[p + 4], alphaEn = u32[p + 5], zEn = u32[p + 6], color = u32[p + 7], z = u32[p + 8];
    const key = (colorEn ? 1 : 0) | (alphaEn ? 2 : 0) | (zEn ? 4 : 0);
    if (!key) return;
    let pl = this.clearPipelines.get(key);
    if (!pl) {
      const module = this.clearModule || (this.clearModule = this.device.createShaderModule({ code: CLEAR_SHADER }));
      pl = this.device.createRenderPipeline({ layout: this.device.createPipelineLayout({ bindGroupLayouts: [this.clearLayout] }),
        vertex: { module, entryPoint: 'vmain' }, fragment: { module, entryPoint: 'fmain', targets: [{ format: 'rgba8unorm', writeMask: (colorEn ? 7 : 0) | (alphaEn ? 8 : 0) }] },
        primitive: { topology: 'triangle-list' }, depthStencil: { format: 'depth32float', depthWriteEnabled: !!zEn, depthCompare: 'always' } });
      this.clearPipelines.set(key, pl);
    }
    const f = this.scratchF;
    f[0] = ((color >> 16) & 255) / 255; f[1] = ((color >> 8) & 255) / 255; f[2] = (color & 255) / 255; f[3] = (color >>> 24) / 255;
    f[4] = 1 - z / 16777216; f[5] = f[6] = f[7] = 0;
    const pass = this.efbPass();
    const a = this.uniform(32);
    pass.setPipeline(pl); this.passPipeline = null;
    pass.setBindGroup(0, a.chunk.clear, [a.offset]);
    pass.setScissorRect(sc[0], sc[1], sc[2], sc[3]);
    pass.draw(3);
  }

  efbCopy(p) {
    const u32 = this.u32, i32 = this.i32, f32 = this.f32;
    const dst = this.tex(u32[p]); if (!dst) return;
    const isDepth = u32[p + 1] !== 0, l = i32[p + 2], t = i32[p + 3], r = i32[p + 4], b = i32[p + 5], half = u32[p + 6], linear = u32[p + 7];
    const dstFormat = u32[p + 8], isIntensity = u32[p + 9], gamma = f32[p + 10], clampBits = u32[p + 11], c0 = u32[p + 12], c1 = u32[p + 13], c2 = u32[p + 14], hasAlpha = u32[p + 15];
    this.ensureEfb();
    this.endPass();
    if (dst.used === this.serial) this.flush();
    let pl = this.copyPipelines.get(isDepth ? 1 : 0);
    if (!pl) {
      const module = this.device.createShaderModule({ code: copyShader(isDepth) });
      pl = this.device.createRenderPipeline({ layout: this.device.createPipelineLayout({ bindGroupLayouts: [isDepth ? this.copyDepthLayout : this.copyLayout] }),
        vertex: { module, entryPoint: 'vmain' }, fragment: { module, entryPoint: 'fmain', targets: [{ format: 'rgba8unorm' }] }, primitive: { topology: 'triangle-list' } });
      this.copyPipelines.set(isDepth ? 1 : 0, pl);
    }
    // source rectangle is in native EFB pixels (640x528 space)
    const NW = this.efbW / this.scale, NH = this.efbH / this.scale;
    const f = this.scratchF, u = this.scratchU;
    f[0] = l / NW; f[1] = t / NH; f[2] = r / NW; f[3] = b / NH;
    f[4] = clampBits & 1 ? t / NH : 0; f[5] = clampBits & 2 ? b / NH : 1; f[6] = 1 / NH; f[7] = gamma > 0 ? 1 / gamma : 1;
    u[8] = c0; u[9] = c1; u[10] = c2; u[11] = 0;
    u[12] = dstFormat; u[13] = isIntensity; u[14] = hasAlpha; u[15] = (c0 || c2) ? 1 : 0;
    const a = this.uniform(64);
    const entries = [{ binding: 0, resource: { buffer: a.chunk.buffer, size: 64 } }];
    if (!isDepth) entries.push({ binding: 1, resource: (linear || half) ? this.linear : this.nearest });
    entries.push({ binding: 2, resource: isDepth ? this.efbDepthView : this.efbColorView });
    const bg = this.device.createBindGroup({ layout: isDepth ? this.copyDepthLayout : this.copyLayout, entries });
    const pass = this.enc().beginRenderPass({ colorAttachments: [{ view: dst.gpu.createView({ baseMipLevel: 0, mipLevelCount: 1 }), loadOp: 'clear', storeOp: 'store', clearValue: [0, 0, 0, 1] }] });
    pass.setPipeline(pl); pass.setBindGroup(0, bg, [a.offset]); pass.draw(3); pass.end();
    dst.used = this.serial;
  }

  blit(src, uvRect, targetView, format, vp, linear) {
    let pl = this.blitPipelines.get(format);
    if (!pl) {
      const module = this.blitModule || (this.blitModule = this.device.createShaderModule({ code: BLIT_SHADER }));
      pl = this.device.createRenderPipeline({ layout: this.device.createPipelineLayout({ bindGroupLayouts: [this.blitLayout] }),
        vertex: { module, entryPoint: 'vmain' }, fragment: { module, entryPoint: 'fmain', targets: [{ format }] }, primitive: { topology: 'triangle-list' } });
      this.blitPipelines.set(format, pl);
    }
    const f = this.scratchF; f[0] = uvRect[0]; f[1] = uvRect[1]; f[2] = uvRect[2]; f[3] = uvRect[3];
    const a = this.uniform(16);
    const bg = this.device.createBindGroup({ layout: this.blitLayout, entries: [{ binding: 0, resource: { buffer: a.chunk.buffer, size: 16 } }, { binding: 1, resource: linear ? this.linear : this.nearest }, { binding: 2, resource: src.view }] });
    const pass = this.enc().beginRenderPass({ colorAttachments: [{ view: targetView, loadOp: vp ? 'load' : 'clear', storeOp: 'store', clearValue: [0, 0, 0, 1] }] });
    pass.setPipeline(pl); pass.setBindGroup(0, bg, [a.offset]);
    if (vp) pass.setViewport(vp[0], vp[1], vp[2], vp[3], 0, 1);
    pass.draw(3); pass.end();
  }

  present(p) {
    const u32 = this.u32, i32 = this.i32, sh = this.shared >> 2;
    const t = this.tex(u32[p]);
    const l = i32[p + 1], top = i32[p + 2], r = i32[p + 3], b = i32[p + 4];
    const w = Math.max(1, r - l), h = Math.max(1, b - top);
    this.endPass();
    if (t && t.gpu) {
      if (this.canvas.width !== w || this.canvas.height !== h) { this.canvas.width = w; this.canvas.height = h; }
      this.blit(t, [l / t.w, top / t.h, r / t.w, b / t.h], this.ctx.getCurrentTexture().createView(), this.format, null, false);
    }
    this.flush();
    this.stats.frames++; this.stats.drawsLast = this.stats.draws; this.stats.draws = 0;
    if (this.onPresent) this.onPresent(this);   // may delay the acknowledgement (comparison view)
    else this.ack();
  }
  ack() { const sh = this.shared >> 2; Atomics.add(this.u32, sh + (S.FRAMES_DONE >> 2), 1); Atomics.notify(this.i32, sh + (S.FRAMES_DONE >> 2)); }
}
