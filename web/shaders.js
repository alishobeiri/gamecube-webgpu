// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: WGSL shaders.
//
// GX_SHADER is a hand port to WGSL of the "ubershaders" Dolphin generates as GLSL
// (vendor/dolphin/Source/Core/VideoCommon/UberShaderVertex.cpp, UberShaderPixel.cpp,
// UberShaderCommon.cpp, PixelShaderGen.cpp; Copyright Dolphin Emulator Project, GPL-2.0-or-later).
// One vertex + one pixel shader emulate every GameCube material: the TEV stage settings, texture
// coordinate generation, lighting, alpha test and fog are read from uniform blocks whose layout is
// exactly Dolphin's VertexShaderConstants / PixelShaderConstants (ConstantManager.h), which the
// emulator core sends unchanged.

const VS_BLOCK = /* wgsl */`
struct Light { color: vec4i, cosatt: vec4f, distatt: vec4f, pos: vec4f, dir: vec4f }
struct VSBlock {
  components: u32, xfmem_dualTexInfo: u32, xfmem_numColorChans: u32, missing_color_hex: u32,
  missing_color_value: vec4f,
  posnormalmatrix: array<vec4f, 6>,
  projection: array<vec4f, 4>,
  materials: array<vec4i, 4>,
  lights: array<Light, 8>,
  texmatrices: array<vec4f, 24>,
  transformmatrices: array<vec4f, 64>,
  normalmatrices: array<vec4f, 32>,
  posttransformmatrices: array<vec4f, 64>,
  pixelcentercorrection: vec4f,
  viewport: vec2f, pad2: vec2f,
  xfmem_pack1: array<vec4u, 8>,
  cached_normal: vec4f, cached_tangent: vec4f, cached_binormal: vec4f,
  loader: array<vec4u, 4>,
  // Added by gpu.js after Dolphin's block: the viewport, applied here instead of with setViewport
  // (WebGPU viewports must lie inside the render target, GameCube ones need not).
  gcw_vp: vec4f,      // xy = scale, zw = offset (in clip space)
  gcw_depth: vec4f,   // x = near, y = far - near
}`;

const PS_BLOCK = /* wgsl */`
struct PSBlock {
  colors: array<vec4i, 4>, kcolors: array<vec4i, 4>, alpha: vec4i, texdims: array<vec4i, 8>,
  zbias: array<vec4i, 2>, indtexscale: array<vec4i, 2>, indtexmtx: array<vec4i, 6>,
  fogcolor: vec4i, fogi: vec4i, fogf: vec4f, fogrange: array<vec4f, 3>, zslope: vec4f,
  efbscale: vec2f, genmode: u32, alphaTest: u32,
  fogParam3: u32, fogRangeBase: u32, dstalpha: u32, ztex_op: u32,
  late_ztest: u32, rgba6_format: u32, dither: u32, bounding_box: u32,
  pack1: array<vec4u, 16>,   // xy combiners, z tevind, w iref
  pack2: array<vec4u, 8>,    // x tevorder, y tevksel, zw sampler state
  konst: array<vec4i, 32>,
  blend_enable: u32, blend_src_factor: u32, blend_src_factor_alpha: u32, blend_dst_factor: u32,
  blend_dst_factor_alpha: u32, blend_subtract: u32, blend_subtract_alpha: u32,
  logic_op_enable: u32, logic_op_mode: u32, time_ms: u32,
}`;

// opts: { dualSrc: bool, pixelDepth: bool }
export function gxShader(opts) {
  const fout = opts.dualSrc
    ? `@location(0) @blend_src(0) c0: vec4f, @location(0) @blend_src(1) c1: vec4f,`
    : `@location(0) c0: vec4f,`;
  return /* wgsl */`
${opts.dualSrc ? 'enable dual_source_blending;' : ''}
${VS_BLOCK}
${PS_BLOCK}
@group(0) @binding(0) var<uniform> vs: VSBlock;
@group(0) @binding(1) var<uniform> ps: PSBlock;
@group(1) @binding(0) var tex0: texture_2d<f32>;
@group(1) @binding(1) var tex1: texture_2d<f32>;
@group(1) @binding(2) var tex2: texture_2d<f32>;
@group(1) @binding(3) var tex3: texture_2d<f32>;
@group(1) @binding(4) var tex4: texture_2d<f32>;
@group(1) @binding(5) var tex5: texture_2d<f32>;
@group(1) @binding(6) var tex6: texture_2d<f32>;
@group(1) @binding(7) var tex7: texture_2d<f32>;
@group(1) @binding(8) var samp0: sampler;
@group(1) @binding(9) var samp1: sampler;
@group(1) @binding(10) var samp2: sampler;
@group(1) @binding(11) var samp3: sampler;
@group(1) @binding(12) var samp4: sampler;
@group(1) @binding(13) var samp5: sampler;
@group(1) @binding(14) var samp6: sampler;
@group(1) @binding(15) var samp7: sampler;

fn bf(v: u32, o: u32, n: u32) -> u32 { return extractBits(v, o, n); }

// =========================================================================== vertex shader
struct VIn {
  @location(0) rawpos: vec4f,
  @location(1) posmtx: vec4u,
  @location(2) rawnormal: vec3f,
  @location(3) rawtangent: vec3f,
  @location(4) rawbinormal: vec3f,
  @location(5) rawcolor0: vec4f,
  @location(6) rawcolor1: vec4f,
  @location(7) rawtex0: vec3f,
  @location(8) rawtex1: vec3f,
  @location(9) rawtex2: vec3f,
  @location(10) rawtex3: vec3f,
  @location(11) rawtex4: vec3f,
  @location(12) rawtex5: vec3f,
  @location(13) rawtex6: vec3f,
  @location(14) rawtex7: vec3f,
}
struct VOut {
  @builtin(position) pos: vec4f,
  @location(0) colors_0: vec4f,
  @location(1) colors_1: vec4f,
  @location(2) tex0: vec3f,
  @location(3) tex1: vec3f,
  @location(4) tex2: vec3f,
  @location(5) tex3: vec3f,
  @location(6) tex4: vec3f,
  @location(7) tex5: vec3f,
  @location(8) tex6: vec3f,
  @location(9) tex7: vec3f,
}

fn calcLight(index: u32, attnfunc: u32, diffusefunc: u32, pos: vec3f, normal: vec3f) -> vec4i {
  var ldir: vec3f;
  var attn: f32;
  let lpos = vs.lights[index].pos.xyz;
  let ldirv = vs.lights[index].dir.xyz;
  let cosatt = vs.lights[index].cosatt.xyz;
  let distatt = vs.lights[index].distatt.xyz;
  switch attnfunc {
    case 0u, 2u {   // none, directional
      ldir = normalize(lpos - pos);
      attn = 1.0;
      if (length(ldir) == 0.0) { ldir = normal; }
    }
    case 1u {       // specular
      ldir = normalize(lpos - pos);
      attn = select(0.0, max(0.0, dot(normal, ldirv)), dot(normal, ldir) >= 0.0);
      var da = distatt;
      if (diffusefunc != 0u) { da = normalize(distatt); }
      attn = max(0.0, dot(cosatt, vec3f(1.0, attn, attn * attn))) / dot(da, vec3f(1.0, attn, attn * attn));
    }
    case 3u {       // spot
      ldir = lpos - pos;
      let dist2 = dot(ldir, ldir);
      let dist = sqrt(dist2);
      ldir = ldir / dist;
      attn = max(0.0, dot(ldir, ldirv));
      attn = max(0.0, cosatt.x + cosatt.y * attn + cosatt.z * attn * attn) / dot(distatt, vec3f(1.0, dist, dist2));
    }
    default { attn = 1.0; ldir = normal; }
  }
  let col = vec4f(vs.lights[index].color);
  switch diffusefunc {
    case 0u { return vec4i(round(attn * col)); }
    case 1u { return vec4i(round(attn * dot(ldir, normal) * col)); }
    case 2u { return vec4i(round(attn * max(0.0, dot(ldir, normal)) * col)); }
    default { return vec4i(0); }
  }
}

@vertex fn vmain(in: VIn) -> VOut {
  var o: VOut;
  let components = vs.components;
  let rawpos = in.rawpos;
  var P0: vec4f; var P1: vec4f; var P2: vec4f;
  var N0: vec3f; var N1: vec3f; var N2: vec3f;
  if ((components & 256u) != 0u) {          // per-vertex position matrix
    let posidx = i32(in.posmtx.x);
    P0 = vs.transformmatrices[posidx];
    P1 = vs.transformmatrices[posidx + 1];
    P2 = vs.transformmatrices[posidx + 2];
    var normidx = posidx;
    if (posidx >= 32) { normidx = posidx - 32; }
    N0 = vs.normalmatrices[normidx].xyz;
    N1 = vs.normalmatrices[normidx + 1].xyz;
    N2 = vs.normalmatrices[normidx + 2].xyz;
  } else {
    P0 = vs.posnormalmatrix[0]; P1 = vs.posnormalmatrix[1]; P2 = vs.posnormalmatrix[2];
    N0 = vs.posnormalmatrix[3].xyz; N1 = vs.posnormalmatrix[4].xyz; N2 = vs.posnormalmatrix[5].xyz;
  }
  let pos = vec4f(dot(P0, rawpos), dot(P1, rawpos), dot(P2, rawpos), 1.0);
  var cp = vec4f(dot(vs.projection[0], pos), dot(vs.projection[1], pos), dot(vs.projection[2], pos), dot(vs.projection[3], pos));

  var rawnormal = vs.cached_normal.xyz;
  var rawtangent = vs.cached_tangent.xyz;
  var rawbinormal = vs.cached_binormal.xyz;
  if ((components & 512u) != 0u) { rawnormal = in.rawnormal; }
  if ((components & 1024u) != 0u) { rawtangent = in.rawtangent; }
  if ((components & 2048u) != 0u) { rawbinormal = in.rawbinormal; }
  let normal = normalize(vec3f(dot(N0, rawnormal), dot(N1, rawnormal), dot(N2, rawnormal)));
  let tangent = vec3f(dot(N0, rawtangent), dot(N1, rawtangent), dot(N2, rawtangent));
  let binormal = vec3f(dot(N0, rawbinormal), dot(N1, rawbinormal), dot(N2, rawbinormal));

  // ---- vertex colours and lighting
  var vcol: array<vec4f, 2>;
  if ((components & 12288u) == 12288u) { vcol[0] = in.rawcolor0; vcol[1] = in.rawcolor1; }
  else if ((components & 4096u) != 0u) { vcol[0] = in.rawcolor0; vcol[1] = in.rawcolor0; }
  else if ((components & 8192u) != 0u) { vcol[0] = in.rawcolor1; vcol[1] = in.rawcolor1; }
  else { vcol[0] = vs.missing_color_value; vcol[1] = vs.missing_color_value; }

  var colors: array<vec4f, 2>;
  for (var chan = 0u; chan < 2u; chan++) {
    let colorreg = vs.xfmem_pack1[chan].z;
    let alphareg = vs.xfmem_pack1[chan].w;
    var mat = vs.materials[chan + 2u];
    var lacc = vec4i(255);
    let vc = vec4i(round(vcol[chan] * 255.0));
    if (bf(colorreg, 0u, 1u) != 0u) { mat = vec4i(vc.xyz, mat.w); }
    if (bf(alphareg, 0u, 1u) != 0u) { mat.w = vc.w; }
    if (bf(colorreg, 1u, 1u) != 0u) {
      if (bf(colorreg, 6u, 1u) != 0u) { lacc = vec4i(vc.xyz, lacc.w); }
      else { lacc = vec4i(vs.materials[chan].xyz, lacc.w); }
      let light_mask = bf(colorreg, 2u, 4u) | (bf(colorreg, 11u, 4u) << 4u);
      let attnfunc = bf(colorreg, 9u, 2u);
      let diffusefunc = bf(colorreg, 7u, 2u);
      for (var li = 0u; li < 8u; li++) {
        if ((light_mask & (1u << li)) != 0u) {
          let c = calcLight(li, attnfunc, diffusefunc, pos.xyz, normal);
          lacc = vec4i(lacc.xyz + c.xyz, lacc.w);
        }
      }
    }
    if (bf(alphareg, 1u, 1u) != 0u) {
      if (bf(alphareg, 6u, 1u) != 0u) {
        if ((components & (4096u << chan)) != 0u) { lacc.w = vc.w; }
        else if ((components & 4096u) != 0u) { lacc.w = i32(round(vcol[0].w * 255.0)); }
        else { lacc.w = 255; }
      } else {
        lacc.w = vs.materials[chan].w;
      }
      let light_mask = bf(alphareg, 2u, 4u) | (bf(alphareg, 11u, 4u) << 4u);
      let attnfunc = bf(alphareg, 9u, 2u);
      let diffusefunc = bf(alphareg, 7u, 2u);
      for (var li = 0u; li < 8u; li++) {
        if ((light_mask & (1u << li)) != 0u) {
          lacc.w += calcLight(li, attnfunc, diffusefunc, pos.xyz, normal).w;
        }
      }
    }
    lacc = clamp(lacc, vec4i(0), vec4i(255));
    colors[chan] = vec4f((mat * (lacc + (lacc >> vec4u(7u)))) >> vec4u(8u)) / 255.0;
  }

  // ---- texture coordinate generation
  let rawtex = array<vec3f, 8>(in.rawtex0, in.rawtex1, in.rawtex2, in.rawtex3, in.rawtex4, in.rawtex5, in.rawtex6, in.rawtex7);
  var otex: array<vec3f, 8>;
  for (var texgen = 0u; texgen < 8u; texgen++) {
    var coord = vec4f(0.0, 0.0, 1.0, 1.0);
    let texMtxInfo = vs.xfmem_pack1[texgen].x;
    let sourcerow = bf(texMtxInfo, 7u, 5u);
    switch sourcerow {
      case 0u { coord = vec4f(rawpos.xyz, coord.w); }
      case 1u { if ((components & 512u) != 0u) { coord = vec4f(in.rawnormal, coord.w); } }
      case 3u { if ((components & 1024u) != 0u) { coord = vec4f(in.rawtangent, coord.w); } }
      case 4u { if ((components & 2048u) != 0u) { coord = vec4f(in.rawbinormal, coord.w); } }
      case 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u {
        let t = sourcerow - 5u;
        if ((components & (65536u << t)) != 0u) { coord = vec4f(rawtex[t].x, rawtex[t].y, 1.0, 1.0); }
      }
      default {}
    }
    if (bf(texMtxInfo, 2u, 1u) == 0u) { coord.z = 1.0; }   // input form AB11

    let texgentype = bf(texMtxInfo, 4u, 3u);
    var output_tex: vec3f;
    switch texgentype {
      case 1u {   // emboss map
        let light = bf(texMtxInfo, 15u, 3u);
        let source = bf(texMtxInfo, 12u, 3u);
        output_tex = otex[source];
        let ldir = normalize(vs.lights[light].pos.xyz - pos.xyz);
        output_tex += vec3f(dot(ldir, tangent), dot(ldir, binormal), 0.0);
      }
      case 2u { output_tex = vec3f(colors[0].x, colors[0].y, 1.0); }
      case 3u { output_tex = vec3f(colors[1].x, colors[1].y, 1.0); }
      default {   // regular
        let stq = bf(texMtxInfo, 1u, 1u) == 1u;
        if ((components & (1u << texgen)) != 0u) {
          let tmp = i32(rawtex[texgen].z);
          output_tex = vec3f(dot(coord, vs.transformmatrices[tmp]), dot(coord, vs.transformmatrices[tmp + 1]), 1.0);
          if (stq) { output_tex.z = dot(coord, vs.transformmatrices[tmp + 2]); }
        } else {
          output_tex = vec3f(dot(coord, vs.texmatrices[3u * texgen]), dot(coord, vs.texmatrices[3u * texgen + 1u]), 1.0);
          if (stq) { output_tex.z = dot(coord, vs.texmatrices[3u * texgen + 2u]); }
        }
      }
    }
    if (vs.xfmem_dualTexInfo != 0u) {
      let postMtxInfo = vs.xfmem_pack1[texgen].y;
      let base_index = bf(postMtxInfo, 0u, 6u);
      let Q0 = vs.posttransformmatrices[base_index & 0x3fu];
      let Q1 = vs.posttransformmatrices[(base_index + 1u) & 0x3fu];
      let Q2 = vs.posttransformmatrices[(base_index + 2u) & 0x3fu];
      if (bf(postMtxInfo, 8u, 1u) != 0u) { output_tex = normalize(output_tex); }
      output_tex = vec3f(dot(Q0.xyz, output_tex) + Q0.w, dot(Q1.xyz, output_tex) + Q1.w, dot(Q2.xyz, output_tex) + Q2.w);
    }
    if (texgentype == 0u && output_tex.z == 0.0) {
      output_tex = vec3f(clamp(output_tex.xy / 2.0, vec2f(-1.0), vec2f(1.0)), output_tex.z);
    }
    otex[texgen] = output_tex;
  }

  if (vs.xfmem_numColorChans == 0u) { colors[0] = vec4f(0.0); }
  if (vs.xfmem_numColorChans <= 1u) { colors[1] = vec4f(0.0); }

  // Console depth -1..0 becomes 1 (near) .. 0 (far), then the pixel-centre correction.
  let pcc = vs.pixelcentercorrection;
  cp.z = cp.w * pcc.w - cp.z * pcc.z;
  cp = vec4f(cp.xy * sign(pcc.xy * vec2f(1.0, -1.0)), cp.zw);
  cp = vec4f(cp.xy - cp.w * pcc.xy, cp.zw);
  // gc-webgpu: viewport and depth range.
  cp = vec4f(cp.xy * vs.gcw_vp.xy + vs.gcw_vp.zw * cp.w, cp.z * vs.gcw_depth.y + vs.gcw_depth.x * cp.w, cp.w);

  o.pos = cp;
  o.colors_0 = colors[0]; o.colors_1 = colors[1];
  o.tex0 = otex[0]; o.tex1 = otex[1]; o.tex2 = otex[2]; o.tex3 = otex[3];
  o.tex4 = otex[4]; o.tex5 = otex[5]; o.tex6 = otex[6]; o.tex7 = otex[7];
  return o;
}

// =========================================================================== pixel shader
fn idot3(x: vec3i, y: vec3i) -> i32 { let t = x * y; return t.x + t.y + t.z; }
fn idot4(x: vec4i, y: vec4i) -> i32 { let t = x * y; return t.x + t.y + t.z + t.w; }

// uv is in 1/128 texel units of the texture bound to this texture map.
fn sampleTexture(texmap: u32, uv: vec2i, ddx: vec2f, ddy: vec2f) -> vec4i {
  let size = vec2f(ps.texdims[texmap].xy * 128);
  let c = vec2f(uv) / size;
  let tm0 = ps.pack2[texmap].z;
  let lodscale = exp2(f32(extractBits(i32(tm0), 8u, 16u)) / 256.0);
  let gx = ddx / size * lodscale;
  let gy = ddy / size * lodscale;
  var col: vec4f;
  switch texmap {
    case 0u { col = textureSampleGrad(tex0, samp0, c, gx, gy); }
    case 1u { col = textureSampleGrad(tex1, samp1, c, gx, gy); }
    case 2u { col = textureSampleGrad(tex2, samp2, c, gx, gy); }
    case 3u { col = textureSampleGrad(tex3, samp3, c, gx, gy); }
    case 4u { col = textureSampleGrad(tex4, samp4, c, gx, gy); }
    case 5u { col = textureSampleGrad(tex5, samp5, c, gx, gy); }
    case 6u { col = textureSampleGrad(tex6, samp6, c, gx, gy); }
    default { col = textureSampleGrad(tex7, samp7, c, gx, gy); }
  }
  return vec4i(round(col * 255.0));
}

fn swizzle(s: u32, color: vec4i) -> vec4i {
  let k0 = ps.pack2[s * 2u].y;
  let k1 = ps.pack2[s * 2u + 1u].y;
  return vec4i(color[bf(k0, 0u, 2u)], color[bf(k0, 2u, 2u)], color[bf(k1, 0u, 2u)], color[bf(k1, 2u, 2u)]);
}

fn wrapCoord(coord: i32, mode: u32) -> i32 {
  if (mode == 0u) { return coord; }
  if (mode < 6u) { return coord & (0xfffe >> mode); }
  return 0;
}

// TEV's linear interpolate, plus bias, add/subtract and scale
fn tevLerp3(A: vec3i, B: vec3i, C0: vec3i, D0: vec3i, bias: u32, op: bool, scale: u32) -> vec3i {
  let C = C0 + (C0 >> vec3u(7u));
  var D = D0;
  if (bias == 1u) { D += vec3i(128); } else if (bias == 2u) { D -= vec3i(128); }
  var lerp = (A << vec3u(8u)) + (B - A) * C;
  if (scale != 3u) {
    lerp = lerp << vec3u(scale);
    D = D << vec3u(scale);
    lerp = lerp + vec3i(select(128, 127, op));
  }
  var result = lerp >> vec3u(8u);
  if (op) { result = D - result; } else { result = D + result; }
  if (scale == 3u) { result = result >> vec3u(1u); }
  return result;
}

fn tevCompare(op: u32, a: vec3i, b: vec3i) -> bool {
  switch op {
    case 0u { return a.r > b.r; }
    case 1u { return a.r == b.r; }
    case 2u { return (a.r | (a.g << 8u)) > (b.r | (b.g << 8u)); }
    case 3u { return a.r == b.r && a.g == b.g; }
    case 4u { return (a.r | (a.g << 8u) | (a.b << 16u)) > (b.r | (b.g << 8u) | (b.b << 16u)); }
    case 5u { return a.r == b.r && a.g == b.g && a.b == b.b; }
    default { return false; }
  }
}

fn alphaCompare(a: i32, b: i32, compare: u32) -> bool {
  switch compare {
    case 0u { return false; }
    case 1u { return a < b; }
    case 2u { return a == b; }
    case 3u { return a <= b; }
    case 4u { return a > b; }
    case 5u { return a != b; }
    case 6u { return a >= b; }
    default { return true; }
  }
}

fn selectColorInput(r: array<vec4i, 4>, tex: vec4i, ras: vec4i, konst: vec4i, index: u32) -> vec3i {
  switch index {
    case 0u { return r[0].rgb; }
    case 1u { return r[0].aaa; }
    case 2u { return r[1].rgb; }
    case 3u { return r[1].aaa; }
    case 4u { return r[2].rgb; }
    case 5u { return r[2].aaa; }
    case 6u { return r[3].rgb; }
    case 7u { return r[3].aaa; }
    case 8u { return tex.rgb; }
    case 9u { return tex.aaa; }
    case 10u { return ras.rgb; }
    case 11u { return ras.aaa; }
    case 12u { return vec3i(255); }
    case 13u { return vec3i(128); }
    case 14u { return konst.rgb; }
    default { return vec3i(0); }
  }
}

fn selectAlphaInput(r: array<vec4i, 4>, tex: vec4i, ras: vec4i, konst: vec4i, index: u32) -> i32 {
  switch index {
    case 0u { return r[0].a; }
    case 1u { return r[1].a; }
    case 2u { return r[2].a; }
    case 3u { return r[3].a; }
    case 4u { return tex.a; }
    case 5u { return ras.a; }
    case 6u { return konst.a; }
    default { return 0; }
  }
}

struct FOut {
  ${fout}
  ${opts.pixelDepth ? '@builtin(frag_depth) depth: f32,' : ''}
}

@fragment fn fmain(in: VOut) -> FOut {
  let rawpos = in.pos;
  let num_stages = bf(ps.genmode, 10u, 4u);
  let numTexgen = bf(ps.genmode, 0u, 4u);

  // Texture coordinates in 1/128 texel units, and their screen-space derivatives (needed up front:
  // WGSL only allows implicit derivatives outside of branches).
  let tc = array<vec3f, 8>(in.tex0, in.tex1, in.tex2, in.tex3, in.tex4, in.tex5, in.tex6, in.tex7);
  var fuv: array<vec2f, 8>;
  var fixuv: array<vec2i, 8>;
  var duvdx: array<vec2f, 8>;
  var duvdy: array<vec2f, 8>;
  for (var i = 0u; i < 8u; i++) {
    let t = tc[i];
    var st = t.xy;
    if (t.z != 0.0) { st = t.xy / t.z; }
    fuv[i] = st * vec2f(ps.texdims[i].zw * 128);
    fixuv[i] = vec2i(clamp(fuv[i], vec2f(-2147483000.0), vec2f(2147483000.0)));
  }
  duvdx[0] = dpdx(fuv[0]); duvdy[0] = dpdy(fuv[0]);
  duvdx[1] = dpdx(fuv[1]); duvdy[1] = dpdy(fuv[1]);
  duvdx[2] = dpdx(fuv[2]); duvdy[2] = dpdy(fuv[2]);
  duvdx[3] = dpdx(fuv[3]); duvdy[3] = dpdy(fuv[3]);
  duvdx[4] = dpdx(fuv[4]); duvdy[4] = dpdy(fuv[4]);
  duvdx[5] = dpdx(fuv[5]); duvdy[5] = dpdy(fuv[5]);
  duvdx[6] = dpdx(fuv[6]); duvdy[6] = dpdy(fuv[6]);
  duvdx[7] = dpdx(fuv[7]); duvdy[7] = dpdy(fuv[7]);

  var tevcoord = vec2i(0);
  var reg = array<vec4i, 4>(ps.colors[0], ps.colors[1], ps.colors[2], ps.colors[3]);
  var texColor = vec4i(0);
  var rawTexColor = vec4i(0);
  var alphaBump = 0;
  let rascol = array<vec4i, 2>(vec4i(round(in.colors_0 * 255.0)), vec4i(round(in.colors_1 * 255.0)));

  for (var stage = 0u; stage <= num_stages; stage++) {
    let cc = ps.pack1[stage].x;
    let ac = ps.pack1[stage].y;
    var order = ps.pack2[stage >> 1u].x;
    if ((stage & 1u) == 1u) { order = order >> 12u; }

    if (numTexgen != 0u) {
      var tex_coord = bf(order, 3u, 3u);
      if (tex_coord >= numTexgen) { tex_coord = 0u; }
      let fixedPoint_uv = fixuv[tex_coord];
      let texture_enabled = (order & 64u) != 0u;

      // Indirect textures
      let tevind = ps.pack1[stage].z;
      if (tevind != 0u) {
        let bs = bf(tevind, 7u, 2u);
        let fmt = bf(tevind, 2u, 2u);
        let bias = bf(tevind, 4u, 3u);
        let bt = bf(tevind, 0u, 2u);
        let matrix_index = bf(tevind, 9u, 2u);
        let matrix_id = bf(tevind, 11u, 2u);
        var indtevtrans = vec2i(0);
        let iref = ps.pack1[bt].w;
        if (iref != 0u) {
          var itc = bf(iref, 0u, 3u);
          if (itc >= numTexgen) { itc = 0u; }
          let itexmap = bf(iref, 8u, 3u);
          var sh = ps.indtexscale[bt >> 1u].xy;
          if ((bt & 1u) != 0u) { sh = ps.indtexscale[bt >> 1u].zw; }
          let iuv = fixuv[itc] >> vec2u(sh);
          let iscale = exp2(-vec2f(sh));
          let isample = sampleTexture(itexmap, iuv, duvdx[itc] * iscale, duvdy[itc] * iscale);
          var indcoord = vec3i(isample.a, isample.b, isample.g);
          if (bs != 0u) { alphaBump = indcoord[bs - 1u]; }
          let b3 = vec3i(i32(bias & 1u), i32((bias >> 1u) & 1u), i32((bias >> 2u) & 1u));
          switch fmt {
            case 0u { indcoord = indcoord - b3 * 128; alphaBump = alphaBump & 0xf8; }
            case 1u { indcoord = (indcoord >> vec3u(3u)) + b3; alphaBump = alphaBump << 5u; }
            case 2u { indcoord = (indcoord >> vec3u(4u)) + b3; alphaBump = alphaBump << 4u; }
            default { indcoord = (indcoord >> vec3u(5u)) + b3; alphaBump = alphaBump << 3u; }
          }
          if (matrix_index != 0u) {
            let mtxidx = 2u * (matrix_index - 1u);
            let shift = ps.indtexmtx[mtxidx].w;
            switch matrix_id {
              case 0u { indtevtrans = vec2i(idot3(ps.indtexmtx[mtxidx].xyz, indcoord), idot3(ps.indtexmtx[mtxidx + 1u].xyz, indcoord)) >> vec2u(3u); }
              case 1u { indtevtrans = (fixedPoint_uv * indcoord.xx) >> vec2u(8u); }
              case 2u { indtevtrans = (fixedPoint_uv * indcoord.yy) >> vec2u(8u); }
              default {}
            }
            if (shift >= 0) { indtevtrans = indtevtrans >> vec2u(u32(shift)); }
            else { indtevtrans = indtevtrans << vec2u(u32(-shift) & 31u); }
          }
        }
        let wrapped = vec2i(wrapCoord(fixedPoint_uv.x, bf(tevind, 13u, 3u)), wrapCoord(fixedPoint_uv.y, bf(tevind, 16u, 3u)));
        if ((tevind & 1048576u) != 0u) { tevcoord += wrapped + indtevtrans; }
        else { tevcoord = wrapped + indtevtrans; }
        tevcoord = (tevcoord << vec2u(8u)) >> vec2u(8u);   // s24 overflow
      } else {
        tevcoord = fixedPoint_uv;
      }

      if (texture_enabled) {
        let sampler_num = bf(order, 0u, 3u);
        rawTexColor = sampleTexture(sampler_num, tevcoord, duvdx[tex_coord], duvdy[tex_coord]);
        texColor = swizzle(bf(ac, 2u, 2u), rawTexColor);
      } else {
        texColor = vec4i(255);
      }
    }

    // Rasterised colour and constant colour for this stage
    var ras = vec4i(0);
    let rassel = bf(order, 7u, 3u);
    if (rassel < 2u) { ras = swizzle(bf(ac, 0u, 2u), rascol[rassel]); }
    else if (rassel == 5u) { ras = vec4i(alphaBump); }
    else if (rassel == 6u) { ras = vec4i(alphaBump | (alphaBump >> 5u)); }
    let tevksel = ps.pack2[stage >> 1u].y;
    var konst: vec4i;
    if ((stage & 1u) == 0u) { konst = vec4i(ps.konst[bf(tevksel, 4u, 5u)].rgb, ps.konst[bf(tevksel, 9u, 5u)].a); }
    else { konst = vec4i(ps.konst[bf(tevksel, 14u, 5u)].rgb, ps.konst[bf(tevksel, 19u, 5u)].a); }

    // Colour combiner
    let color_bias = bf(cc, 16u, 2u);
    let color_op = bf(cc, 18u, 1u) != 0u;
    let color_clamp = bf(cc, 19u, 1u) != 0u;
    let color_scale = bf(cc, 20u, 2u);
    let color_dest = bf(cc, 22u, 2u);
    let color_compare_op = (color_scale << 1u) | bf(cc, 18u, 1u);
    let color_A = selectColorInput(reg, texColor, ras, konst, bf(cc, 12u, 4u)) & vec3i(255);
    let color_B = selectColorInput(reg, texColor, ras, konst, bf(cc, 8u, 4u)) & vec3i(255);
    let color_C = selectColorInput(reg, texColor, ras, konst, bf(cc, 4u, 4u)) & vec3i(255);
    let color_D = selectColorInput(reg, texColor, ras, konst, bf(cc, 0u, 4u));
    var color: vec3i;
    if (color_bias != 3u) {
      color = tevLerp3(color_A, color_B, color_C, color_D, color_bias, color_op, color_scale);
    } else {
      if (color_compare_op == 6u) { color = select(vec3i(0), color_C, color_A > color_B); }
      else if (color_compare_op == 7u) { color = select(vec3i(0), color_C, color_A == color_B); }
      else { color = select(vec3i(0), color_C, tevCompare(color_compare_op, color_A, color_B)); }
      color = color_D + color;
    }
    if (color_clamp) { color = clamp(color, vec3i(0), vec3i(255)); }
    else { color = clamp(color, vec3i(-1024), vec3i(1023)); }

    // Alpha combiner
    let alpha_bias = bf(ac, 16u, 2u);
    let alpha_op = bf(ac, 18u, 1u) != 0u;
    let alpha_clamp = bf(ac, 19u, 1u) != 0u;
    let alpha_scale = bf(ac, 20u, 2u);
    let alpha_dest = bf(ac, 22u, 2u);
    let alpha_compare_op = (alpha_scale << 1u) | bf(ac, 18u, 1u);
    let alpha_A = selectAlphaInput(reg, texColor, ras, konst, bf(ac, 13u, 3u)) & 255;
    let alpha_B = selectAlphaInput(reg, texColor, ras, konst, bf(ac, 10u, 3u)) & 255;
    let alpha_C = selectAlphaInput(reg, texColor, ras, konst, bf(ac, 7u, 3u)) & 255;
    let alpha_D = selectAlphaInput(reg, texColor, ras, konst, bf(ac, 4u, 3u));
    var alpha: i32;
    if (alpha_bias != 3u) {
      alpha = tevLerp3(vec3i(alpha_A), vec3i(alpha_B), vec3i(alpha_C), vec3i(alpha_D), alpha_bias, alpha_op, alpha_scale).x;
    } else {
      if (alpha_compare_op == 6u) { alpha = select(0, alpha_C, alpha_A > alpha_B); }
      else if (alpha_compare_op == 7u) { alpha = select(0, alpha_C, alpha_A == alpha_B); }
      else { alpha = select(0, alpha_C, tevCompare(alpha_compare_op, color_A, color_B)); }
      alpha = alpha_D + alpha;
    }
    if (alpha_clamp) { alpha = clamp(alpha, 0, 255); } else { alpha = clamp(alpha, -1024, 1023); }

    reg[color_dest] = vec4i(color, reg[color_dest].a);
    reg[alpha_dest].a = alpha;
  }

  let last_cc = ps.pack1[num_stages].x;
  let last_ac = ps.pack1[num_stages].y;
  var TevResult = vec4i(reg[bf(last_cc, 22u, 2u)].rgb, reg[bf(last_ac, 22u, 2u)].a) & vec4i(255);

  // The depth buffer holds 1 - (console depth); zCoord is the console's 24-bit depth.
  var zCoord = clamp(i32((1.0 - rawpos.z) * 16777216.0), 0, 0xFFFFFF);
  ${opts.pixelDepth ? `
  if ((ps.genmode & 524288u) != 0u) {   // zfreeze
    let screenpos = rawpos.xy * ps.efbscale;
    zCoord = i32(ps.zslope.z + ps.zslope.x * screenpos.x + ps.zslope.y * screenpos.y);
  }` : ''}
  let early_zCoord = zCoord;
  if (ps.ztex_op != 0u) {
    var ztex = ps.zbias[1].w;
    ztex += idot4(rawTexColor, ps.zbias[0]);
    if (ps.ztex_op == 1u) { ztex += zCoord; }
    zCoord = ztex & 0xFFFFFF;
  }

  // Alpha test
  if (ps.alphaTest != 0u) {
    let comp0 = alphaCompare(TevResult.a, ps.alpha.r, bf(ps.alphaTest, 16u, 3u));
    let comp1 = alphaCompare(TevResult.a, ps.alpha.g, bf(ps.alphaTest, 19u, 3u));
    var ok = false;
    switch bf(ps.alphaTest, 22u, 2u) {
      case 0u { ok = comp0 && comp1; }
      case 1u { ok = comp0 || comp1; }
      case 2u { ok = comp0 != comp1; }
      default { ok = comp0 == comp1; }
    }
    if (!ok) { discard; }
  }
  if (TevResult.a == 1) { TevResult.a = 0; }

  if (ps.dither != 0u) {
    let d = vec2i(rawpos.xy) & vec2i(1);
    TevResult = vec4i((TevResult.rgb - (TevResult.rgb >> vec3u(6u))) + vec3i((d.x ^ d.y) * 2 + d.y), TevResult.a);
  }

  // Fog
  let fog_function = bf(ps.fogParam3, 21u, 3u);
  if (fog_function != 0u) {
    var ze: f32;
    if (bf(ps.fogParam3, 20u, 1u) == 0u) {
      ze = (ps.fogf.x * 16777216.0) / f32(ps.fogi.y - (zCoord >> u32(ps.fogi.w)));
    } else {
      ze = ps.fogf.x * f32(zCoord) / 16777216.0;
    }
    if (bf(ps.fogRangeBase, 10u, 1u) != 0u) {
      let offset = (2.0 * (rawpos.x / ps.fogf.w)) - 1.0 - ps.fogf.z;
      let floatindex = clamp(9.0 - abs(offset) * 9.0, 0.0, 9.0);
      let indexlower = u32(floatindex);
      let indexupper = indexlower + 1u;
      let klower = ps.fogrange[indexlower >> 2u][indexlower & 3u];
      let kupper = ps.fogrange[indexupper >> 2u][indexupper & 3u];
      let k = mix(klower, kupper, fract(floatindex));
      ze *= sqrt(offset * offset + k * k) / k;
    }
    var fog = clamp(ze - ps.fogf.y, 0.0, 1.0);
    switch fog_function {
      case 4u { fog = 1.0 - exp2(-8.0 * fog); }
      case 5u { fog = 1.0 - exp2(-8.0 * fog * fog); }
      case 6u { fog = exp2(-8.0 * (1.0 - fog)); }
      case 7u { fog = 1.0 - fog; fog = exp2(-8.0 * fog * fog); }
      default {}
    }
    let ifog = i32(round(fog * 256.0));
    TevResult = vec4i((TevResult.rgb * (256 - ifog) + ps.fogcolor.rgb * ifog) >> vec3u(8u), TevResult.a);
  }

  // Logic ops cannot be done in WebGPU; like Dolphin without logic-op support, approximate the
  // few that can be expressed (the rest fall back to blending set up by gpu.js).
  if (ps.logic_op_enable != 0u) {
    switch ps.logic_op_mode {
      case 0u { TevResult = vec4i(0); }
      case 12u { TevResult = TevResult ^ vec4i(255); }
      case 10u, 15u { TevResult = vec4i(255); }
      default {}
    }
  }

  var out: FOut;
  var rgb: vec3f;
  if (ps.rgba6_format != 0u) { rgb = vec3f(TevResult.rgb >> vec3u(2u)) / 63.0; }
  else { rgb = vec3f(TevResult.rgb) / 255.0; }
  var a: f32;
  if (ps.dstalpha != 0u) { a = f32(bf(ps.dstalpha, 0u, 8u) >> 2u) / 63.0; }
  else { a = f32(TevResult.a >> 2u) / 63.0; }
  out.c0 = vec4f(rgb, a);
  ${opts.dualSrc ? 'out.c1 = vec4f(0.0, 0.0, 0.0, f32(TevResult.a) / 255.0);' : ''}
  ${opts.pixelDepth ? `
  var zb = early_zCoord;
  if (ps.late_ztest != 0u) { zb = zCoord; }
  out.depth = 1.0 - f32(zb) / 16777216.0;` : ''}
  return out;
}
`;
}

// Clears part of the EFB (colour and/or alpha and/or depth chosen by the pipeline's write masks).
export const CLEAR_SHADER = /* wgsl */`
struct U { color: vec4f, depth: vec4f }
@group(0) @binding(0) var<uniform> u: U;
@vertex fn vmain(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * 2.0 - 1.0, u.depth.x, 1.0);
}
@fragment fn fmain() -> @location(0) vec4f { return u.color; }
`;

// Copies a rectangle of the EFB into a texture, converting it the way the console's copy does
// (port of Dolphin's TextureConverterShaderGen.cpp). Also used for the XFB copy.
export function copyShader(isDepth) {
  return /* wgsl */`
struct U {
  rect: vec4f,        // source rectangle in EFB uv: x0, y0, x1, y1
  clamp_tb: vec2f, pixel_height: f32, gamma_rcp: f32,
  coefs: vec4u,       // filter coefficients (w unused)
  dst_format: u32, is_intensity: u32, efb_has_alpha: u32, all_coefs: u32,
}
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(1) var samp: sampler;
@group(0) @binding(2) var efb: ${isDepth ? 'texture_depth_2d' : 'texture_2d<f32>'};
struct VOut { @builtin(position) pos: vec4f, @location(0) uv: vec2f }
@vertex fn vmain(@builtin(vertex_index) i: u32) -> VOut {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  var o: VOut;
  o.pos = vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
  o.uv = mix(u.rect.xy, u.rect.zw, p);
  return o;
}
fn sampleEFB(uv: vec2f, y_offset: f32) -> vec4u {
  let c = vec2f(uv.x, clamp(uv.y + y_offset * u.pixel_height, u.clamp_tb.x, u.clamp_tb.y));
  ${isDepth ? `
  let dims = vec2f(textureDimensions(efb));
  let d = 1.0 - textureLoad(efb, vec2i(clamp(c * dims, vec2f(0.0), dims - vec2f(1.0))), 0);
  let depth = u32(clamp(d, 0.0, 1.0) * 16777216.0);
  return vec4u((depth >> 16u) & 255u, (depth >> 8u) & 255u, depth & 255u, 255u);` : `
  return vec4u(textureSampleLevel(efb, samp, c, 0.0) * 255.0);`}
}
@fragment fn fmain(in: VOut) -> @location(0) vec4f {
  let current_row = sampleEFB(in.uv, 0.0);
  var combined = current_row.rgb * u.coefs.y;
  if (u.all_coefs != 0u) {
    combined += sampleEFB(in.uv, -1.0).rgb * u.coefs.x + sampleEFB(in.uv, 1.0).rgb * u.coefs.z;
  }
  var t = vec4u(combined >> vec3u(6u), select(255u, current_row.a, u.efb_has_alpha != 0u));
  t = min(t & vec4u(0x1ffu), vec4u(255u));
  if (u.gamma_rcp != 1.0) {
    t = vec4u(round(pow(abs(vec4f(t) / 255.0), vec4f(u.gamma_rcp, u.gamma_rcp, u.gamma_rcp, 1.0)) * 255.0));
  }
  if (u.is_intensity != 0u) {
    let v = vec4f(vec3f(t.rgb), 256.0);
    let yuv = vec3u(vec3f(dot(vec4f(66.0, 129.0, 25.0, 16.0), v), dot(vec4f(-38.0, -74.0, 112.0, 128.0), v), dot(vec4f(112.0, -94.0, -18.0, 128.0), v)));
    t = vec4u((yuv >> vec3u(8u)) + ((yuv >> vec3u(7u)) & vec3u(1u)), t.a);
  }
  let f = vec4f(t) / 255.0;
  switch u.dst_format {
    case 0u { let r = f32(t.r & 0xF0u) / 240.0; return vec4f(r); }                       // R4
    case 1u, 8u { return f.rrrr; }                                                      // R8
    case 2u { let ra = vec2f(t.ra & vec2u(0xF0u)) / 240.0; return ra.xxxy; }             // RA4
    case 3u { return f.rrra; }                                                          // RA8
    case 4u { return vec4f(f32(t.r & 0xF8u) / 248.0, f32(t.g & 0xFCu) / 252.0, f32(t.b & 0xF8u) / 248.0, 1.0); }   // RGB565
    case 5u { return vec4f(vec3f(t.rgb & vec3u(0xF8u)) / 248.0, f32(t.a & 0xE0u) / 224.0); }   // RGB5A3
    case 7u { return f.aaaa; }                                                          // A8
    case 9u { return f.gggg; }                                                          // G8
    case 10u { return f.bbbb; }                                                         // B8
    case 11u { return f.rrrg; }                                                         // RG8
    case 12u { return f.gggb; }                                                         // GB8
    case 15u { return vec4f(f.rgb, 1.0); }                                              // XFB
    default { return f; }                                                               // RGBA8
  }
}
`;
}

// Draws part of a texture to a target (the canvas when presenting the XFB, or another texture).
export const BLIT_SHADER = /* wgsl */`
struct U { rect: vec4f }
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(1) var samp: sampler;
@group(0) @binding(2) var tex: texture_2d<f32>;
struct VOut { @builtin(position) pos: vec4f, @location(0) uv: vec2f }
@vertex fn vmain(@builtin(vertex_index) i: u32) -> VOut {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  var o: VOut;
  o.pos = vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
  o.uv = mix(u.rect.xy, u.rect.zw, p);
  return o;
}
@fragment fn fmain(in: VOut) -> @location(0) vec4f { return vec4f(textureSampleLevel(tex, samp, in.uv, 0.0).rgb, 1.0); }
`;
