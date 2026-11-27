// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
// The hi-res 3D's shaders (gl_hires.cpp), GLSL ES 3.10. The fragment code
// follows the DS's own arithmetic -- 6-bit channels, 5-bit alpha, integer
// blends -- as the CPU raster does it (render3d.cpp, kernels_ref.cpp), so a
// pixel the hi-res raster covers as the 1x one does comes out the same.
//
// Designed for Mali-G52 (Panfrost) and tile-based GLES 3.1 GPUs:
//   - Hardware clip-space depth (linear Z for Z-buffer frames, reversed-Z
//     wscale/w for W-buffer frames): no gl_FragDepth write, so hardware
//     Early-Z, Hi-Z and Forward Pixel Kill stay active across every pass.
//   - Pre-expanded RGB666 + 5-bit alpha in the texture arena and pre-expanded
//     toon/edge/fog colours in a per-frame UBO: no c15_to_18 in any fragment
//     shader and no per-draw uniform buffer churn.
//   - Compact 32-byte indexed vertices (packed 9-bit RGB, s16 texcoords,
//     32-bit packed texture descriptor with log2 sizes for shift-addressing)
//     and mediump colour varyings to halve tiler varying bandwidth.
//   - Specialised fragment variants:
//       kNullFS         shadow masks and shadow own-id stencil prep (ZS only)
//       kRasterFS       compiled per pass role (EARLY, ALPHA_TEST, SPLIT_OPQ,
//                       SPLIT_TRANS, WANT_ID) with alpha rejection before RGB
//                       shading.
//       kLinePlanes +   composite compiled for SCALE and per-feature masks
//       kLayer3D +      (NO_DISCARD, EDGE_ON, FOG_ON) so frames without edge
//       kFastMain /     marking, fog or pass-2 pixels pay none of them, and
//       kCompositeMain  edge marking skips depth fetches away from ID edges.
namespace ds::sdl::hires_glsl {

// Shared per-frame UBO (binding 0, std140): raster and composite constants.
// Toon/edge/fog colours are pre-converted to packed 6-bit RGB (r | g<<8 | b<<16)
// on the CPU once per frame; u_post.w holds wscale (> 0 on W-buffer frames,
// 0.0 on Z-buffer frames).
inline constexpr char kFrameUBO[] = R"(
precision highp float; precision highp int;
layout(std140, binding = 0) uniform FrameUbo {
  uvec4 u_ctrl;        // x: dispcnt, y: alpha_ref, z: fog_color (rgb666 | a5<<24), w: fog_offset
  uvec4 u_fog_cfg;     // x: fog_shift, y: fog_alpha, z: mode (0 shown, 1 captured), w: has_bright
  vec4  u_depth_cfg;   // x: wscale (0 on Z-buffer), yzw: unused
  uvec4 u_toon[8];     // 32 pre-expanded rgb666 entries (4 per uvec4)
  uvec4 u_edge[2];     // 8 pre-expanded rgb666 entries (4 per uvec4)
  uvec4 u_density[9];  // 34 fog density entries (4 per uvec4)
};
uint u_toon_at(uint i) { return u_toon[i >> 2][i & 3u]; }
uint u_edge_at(uint i) { return u_edge[i >> 2][i & 3u]; }
uint u_dens_at(uint i) { return u_density[i >> 2][i & 3u]; }
)";

// Minimal vertex shader for stencil-only passes (shadow masks, shadow prep).
inline constexpr char kPosVS[] = R"(#version 310 es
layout(location = 0) in vec4 a_pos;
void main() { gl_Position = a_pos; }
)";

inline constexpr char kNullFS[] = R"(#version 310 es
void main() {}
)";

// Main 3D vertex shader: 32-byte packed vertex, hardware clip-space depth.
inline constexpr char kRasterVS[] = R"(#version 310 es
layout(location = 0) in vec4 a_pos;
layout(location = 1) in uint a_rgb;    // r9 | (g9 << 10) | (b9 << 20)
layout(location = 2) in vec2 a_st;     // s16 12.4 texcoords (converted by vertex fetch)
layout(location = 3) in uvec2 a_poly;  // x: attr, y: tex_pk
out highp vec3 v_rgb;                  // 0..511 vertex colour
out highp vec2 v_st;                   // texel coordinates (s/16, t/16)
flat out uvec2 v_poly;
void main() {
  gl_Position = a_pos;
  v_rgb = vec3(float(a_rgb & 0x3FFu), float((a_rgb >> 10) & 0x3FFu), float((a_rgb >> 20) & 0x3FFu));
  v_st = a_st * 0.0625;
  v_poly = a_poly;
}
)";

// 3D fragment shader. Compiled into lean variants:
//   EARLY_Z     no discard -> layout(early_fragment_tests) in (Mali Early-Z + FPK)
//   SPLIT_OPQ   keep only a == 31 (opaque half of an alpha-31 textured polygon)
//   SPLIT_TRANS keep only a > alpha_ref && a != 31 (blended half)
//   WANT_ID     also writes o_id (location 1) for edge marking / fog
inline constexpr char kRasterFS[] = R"(
#ifdef EARLY_Z
layout(early_fragment_tests) in;
#endif
layout(std430, binding = 0) readonly buffer Texels { uint texels[]; };
in highp vec3 v_rgb;
in highp vec2 v_st;
flat in uvec2 v_poly;
layout(location = 0) out mediump vec4 o_col;
#ifdef WANT_ID
layout(location = 1) out uint o_id;
#endif

// Fetch pre-expanded texel (r6 | g6<<6 | b6<<12 | a5<<18) at DS texel (s, t).
uint fetch(uint tex_pk, int s, int t) {
  uint sw = ((tex_pk >> 21) & 7u) + 3u;
  uint sh = ((tex_pk >> 24) & 7u) + 3u;
  int w = 1 << sw, h = 1 << sh;
  int wm = w - 1, hm = h - 1;
  if ((tex_pk & 0x08000000u) != 0u) {
    if ((tex_pk & 0x20000000u) != 0u && (s & w) != 0) s = wm - (s & wm); else s &= wm;
  } else s = clamp(s, 0, wm);
  if ((tex_pk & 0x10000000u) != 0u) {
    if ((tex_pk & 0x40000000u) != 0u && (t & h) != 0) t = hm - (t & hm); else t &= hm;
  } else t = clamp(t, 0, hm);
  return texels[(tex_pk & 0x1FFFFFu) + uint((t << sw) + s)];
}

void main() {
  uint attr = v_poly.x, tex_pk = v_poly.y;
  uint blendmode = (attr >> 4) & 3u;
  uint polyalpha = (attr >> 16) & 0x1Fu;
  bool textured = (tex_pk & 0x80000000u) != 0u;
  bool decal = (blendmode & 1u) != 0u;

  // Resolve texture sample and alpha FIRST so alpha-tested and split-run
  // discards skip vertex colour unpacking, toon lookup, and RGB shading.
  uint tpk = 0u, ta = 31u;
#ifndef EARLY_Z
  uint a = polyalpha;
#endif
  if (textured) {
    ivec2 st = ivec2(floor(v_st + 0.000625));
    tpk = fetch(tex_pk, st.x, st.y);
    ta = tpk >> 18;
#ifndef EARLY_Z
    if (!decal) a = ((ta + 1u) * (polyalpha + 1u) - 1u) >> 5;
#endif
  }
#ifndef EARLY_Z
#ifdef SPLIT_OPQ
  if (a != 31u || a <= u_ctrl.y) discard;
#elif defined(SPLIT_TRANS)
  if (a <= u_ctrl.y || a == 31u) discard;
#else
  if (a <= u_ctrl.y) discard;
#endif
#endif

  // Vertex colour (0..63).
  uvec3 vc = uvec3(ivec3(round(clamp(v_rgb, 0.0, 511.0))) >> 3) & 0x3Fu;
  uint vr = vc.r, vg = vc.g, vb = vc.b;
  bool highlight = (u_ctrl.x & 2u) != 0u;
  if (blendmode == 2u) {
    if (highlight) { vg = vr; vb = vr; }
    else { uint tc = u_toon_at(vr >> 1); vr = tc & 0x3Fu; vg = (tc >> 8) & 0x3Fu; vb = (tc >> 16) & 0x3Fu; }
  }
  uint r, g, b;
  if (textured) {
    uint tr = tpk & 0x3Fu, tg = (tpk >> 6) & 0x3Fu, tb = (tpk >> 12) & 0x3Fu;
    if (decal) {
      if (ta == 0u) { r = vr; g = vg; b = vb; }
      else if (ta == 31u) { r = tr; g = tg; b = tb; }
      else {
        uint inv = 31u - ta;
        r = (tr * ta + vr * inv) >> 5;
        g = (tg * ta + vg * inv) >> 5;
        b = (tb * ta + vb * inv) >> 5;
      }
    } else {
      r = ((tr + 1u) * (vr + 1u) - 1u) >> 6;
      g = ((tg + 1u) * (vg + 1u) - 1u) >> 6;
      b = ((tb + 1u) * (vb + 1u) - 1u) >> 6;
    }
  } else { r = vr; g = vg; b = vb; }
  if (blendmode == 2u && highlight) {
    uint tc = u_toon_at(vr >> 1);
    r = min(r + (tc & 0x3Fu), 63u);
    g = min(g + ((tc >> 8) & 0x3Fu), 63u);
    b = min(b + ((tc >> 16) & 0x3Fu), 63u);
  }
#ifdef EARLY_Z
  o_col = vec4(vec3(float(r), float(g), float(b)) * (1.0 / 255.0), 1.0);
#else
  uint ab = a == 0u ? 0u : min(255u, (a + 1u) * 8u);
  o_col = vec4(float(r), float(g), float(b), float(ab)) * (1.0 / 255.0);
#endif
#ifdef WANT_ID
  o_id = ((attr >> 24) & 0x3Fu) | ((attr >> 9) & 0x40u) | 0x80u;
#endif
}
)";

inline constexpr char kFullVS[] = R"(#version 310 es
out vec2 v_uv;
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  v_uv = p;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// The 3D layer as the composite reads it (layer3d()). EDGE_ON and FOG_ON are
// compiled independently so games with only edge marking (NSMB) or only fog
// (Golden Sun) pay none of the other's code, registers or texture fetches.
// Edge marking tests polygon IDs first and only fetches depth on an ID change.
inline constexpr char kLayer3D[] = R"(
precision highp usampler2D;
uniform highp sampler2D u_3d, u_depth;
uniform highp usampler2D u_id;
vec4 layer3d(ivec2 p) {
  vec4 c = texelFetch(u_3d, p, 0);
#if defined(EDGE_ON) || defined(FOG_ON)
  uint id = texelFetch(u_id, p, 0).r;
  bool wbuf = u_depth_cfg.x > 0.0;
#if defined(EDGE_ON) && defined(FOG_ON)
  float z = texelFetch(u_depth, p, 0).r;
#endif
#ifdef EDGE_ON
  if ((id & 0x80u) != 0u) {
    uint id6 = id & 0x3Fu;
    ivec2 hi = ivec2(256 * SCALE - 1, 192 * SCALE - 1);
    bool edge = false;
#ifndef FOG_ON
    bool have_z = false;
    float z = 0.0;
#endif
    for (int k = 1; k <= SCALE && !edge; ++k) {
      ivec2 o[4] = ivec2[4](ivec2(k, 0), ivec2(-k, 0), ivec2(0, k), ivec2(0, -k));
      for (int i = 0; i < 4; ++i) {
        ivec2 q = clamp(p + o[i], ivec2(0), hi);
        uint nid = texelFetch(u_id, q, 0).r;
        if ((nid & 0x3Fu) != id6) {
#ifndef FOG_ON
          if (!have_z) { z = texelFetch(u_depth, p, 0).r; have_z = true; }
#endif
          float nz = texelFetch(u_depth, q, 0).r;
          if (wbuf ? (nz < z) : (nz > z)) { edge = true; break; }
        }
      }
    }
    if (edge) {
      uint e = u_edge_at(id6 >> 3);
      c.rgb = vec3(float(e & 0x3Fu), float((e >> 8) & 0x3Fu), float((e >> 16) & 0x3Fu)) * (1.0 / 255.0);
    }
  }
#endif
#ifdef FOG_ON
  if ((id & 0x40u) != 0u) {
#ifndef EDGE_ON
    float z = texelFetch(u_depth, p, 0).r;
#endif
    uint zi = wbuf ? (z > 0.0 ? uint(clamp(u_depth_cfg.x / z + 0.5, 0.0, 16777215.0)) : 16777215u)
                   : uint(z * 16777216.0 + 0.5);
    uint e = 0u, frac = 0u;
    if (zi >= u_ctrl.w) {
      uint zz = ((zi - u_ctrl.w) >> 2) << u_fog_cfg.x;
      e = zz >> 17;
      if (e >= 32u) { e = 32u; frac = 0u; } else frac = zz & 0x1FFFFu;
    }
    uint d = (u_dens_at(e) * (0x20000u - frac) + u_dens_at(e + 1u) * frac) >> 17;
    if (d >= 127u) d = 128u;
    uvec3 rgb = uvec3(round(c.rgb * 255.0));
    uint ab = uint(round(c.a * 255.0)), a = ab == 0u ? 0u : ((ab + 1u) >> 3) - 1u;
    if (u_fog_cfg.y == 0u) {
      uint fc = u_ctrl.z;
      uvec3 f = uvec3(fc & 0x3Fu, (fc >> 8) & 0x3Fu, (fc >> 16) & 0x3Fu);
      rgb = (f * d + rgb * (128u - d)) >> 7;
    }
    a = ((u_ctrl.z >> 24) * d + a * (128u - d)) >> 7;
    ab = a == 0u ? 0u : min(255u, (a + 1u) * 8u);
    c = vec4(vec3(rgb), float(ab)) * (1.0 / 255.0);
  }
#endif
#endif
  return c;
}
)";

// Engine A's kept lines (Engine2D::HiresLine) in a storage buffer, copied as
// they lie in memory, LINE_WORDS words a line. Uses unsigned shifts for power-
// of-two SCALE (2, 4) to avoid signed integer division per fragment.
inline constexpr char kLinePlanes[] = R"(
precision highp sampler2D;
layout(std430, binding = 2) readonly buffer Lines { uint lw[]; };
ivec2 ds_coord(ivec2 p) {
#if SCALE == 2
  return ivec2(uvec2(p) >> 1u);
#elif SCALE == 4
  return ivec2(uvec2(p) >> 2u);
#else
  return ivec2(uvec2(p) / uint(SCALE));
#endif
}
uint px(ivec2 d, int plane) { return lw[d.y * LINE_WORDS + plane * 256 + d.x]; }
uint byte_of(ivec2 d, int plane) { return (lw[d.y * LINE_WORDS + 1024 + plane * 64 + (d.x >> 2)] >> ((d.x & 3) * 8)) & 0xFFu; }
uniform int u_mode;   // 0 shown, 1 captured graphics (no master brightness)
out mediump vec4 o_col;
uint up(uint c, uint f, uint bias) { return c + ((((63u - c) * f) + bias) >> 4); }
uint dn(uint c, uint f, uint bias) { return c - (((c * f) + bias) >> 4); }
uint brighten(uint v, uint f, uint bias) { return up(v & 0x3Fu, f, bias) | (up((v >> 8) & 0x3Fu, f, bias) << 8) | (up((v >> 16) & 0x3Fu, f, bias) << 16); }
uint darken(uint v, uint f, uint bias) { return dn(v & 0x3Fu, f, bias) | (dn((v >> 8) & 0x3Fu, f, bias) << 8) | (dn((v >> 16) & 0x3Fu, f, bias) << 16); }
mediump vec4 expand6(uint o) {
  uvec3 c6 = uvec3(o & 0x3Fu, (o >> 8) & 0x3Fu, (o >> 16) & 0x3Fu);
  return vec4(vec3((c6 << 2) | (c6 >> 4)) * (1.0 / 255.0), 1.0);
}
mediump vec4 finish(uint o, uint mb) {
  if (mb != 0u) {
    uint mode = mb >> 14, f = min(mb & 0x1Fu, 16u);
    if (mode == 1u) o = brighten(o, f, 0u);
    else if (mode == 2u) o = darken(o, f, 0xFu);
  }
  return expand6(o);
}
)";

// Pass 1, every SCALE x pixel, from its class: 0 = 1x pixel is exact; 1 = 3D
// on top with no colour effect after it (master brightness handled right here,
// so fades never fall into pass 2). With NO_DISCARD (when no line in the frame
// has class-2 pixels), omits discard and depth-buffer traffic entirely.
inline constexpr char kFastMain[] = R"(
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy), d = ds_coord(p);
  int base = d.y * LINE_WORDS;
  uint cls = (lw[base + 1409] & 0xFF000000u) != 0u ? byte_of(d, 5) : 0u;
#ifndef NO_DISCARD
  if (cls == 2u) discard;
#endif
  uint mb = (u_fog_cfg.w != 0u && u_mode == 0) ? (lw[base + 1408] >> 16) : 0u;
  if (cls == 1u) {
    vec4 h = layer3d(p);
    if (h.a > 0.0) {
      uvec3 c6 = uvec3(round(h.rgb * 255.0));
      if (mb == 0u) { o_col = vec4(vec3((c6 << 2) | (c6 >> 4)) * (1.0 / 255.0), 1.0); return; }
      o_col = finish(c6.r | (c6.g << 8) | (c6.b << 16), mb);
      return;
    }
    o_col = finish(px(d, 1), mb);
    return;
  }
  o_col = finish(px(d, 0), mb);
}
)";

// Pass 2: engine A's colour effects and master brightness per SCALE x pixel
// (runs only where pass 1 discarded, skipped by hardware Early-Z elsewhere).
inline constexpr char kCompositeMain[] = R"(
uint blend(uint a, uint b, uint eva, uint evb) {
  uint r = min((((a & 0x3Fu) * eva) + ((b & 0x3Fu) * evb) + 8u) >> 4, 0x3Fu);
  uint g = min(((((a >> 8) & 0x3Fu) * eva) + (((b >> 8) & 0x3Fu) * evb) + 8u) >> 4, 0x3Fu);
  uint bl = min(((((a >> 16) & 0x3Fu) * eva) + (((b >> 16) & 0x3Fu) * evb) + 8u) >> 4, 0x3Fu);
  return r | (g << 8) | (bl << 16);
}
uint blend_3d(uint a, uint b) {
  uint eva = ((a >> 24) & 0x1Fu) + 1u, evb = 32u - eva;
  if (eva == 32u) return a & 0xFFFFFFu;
  uint r = min((((a & 0x3Fu) * eva) + ((b & 0x3Fu) * evb) + 16u) >> 5, 0x3Fu);
  uint g = min(((((a >> 8) & 0x3Fu) * eva) + (((b >> 8) & 0x3Fu) * evb) + 16u) >> 5, 0x3Fu);
  uint bl = min(((((a >> 16) & 0x3Fu) * eva) + (((b >> 16) & 0x3Fu) * evb) + 16u) >> 5, 0x3Fu);
  return r | (g << 8) | (bl << 16);
}
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy), d = ds_coord(p);
  int base = d.y * LINE_WORDS;
  uint r0 = lw[base + 1408], r1 = lw[base + 1409];
  uint top = px(d, 2), second = px(d, 3);
  uint top_id = byte_of(d, 0), kind = byte_of(d, 1), talpha = byte_of(d, 2), second_id = byte_of(d, 3), win = byte_of(d, 4);
  vec4 h = layer3d(p);
  uint ha8 = uint(round(h.a * 255.0));
  uint ha = ha8 == 0u ? 0u : ((ha8 + 1u) >> 3) - 1u;
  uvec3 hr = uvec3(round(h.rgb * 255.0));
  uint hpx = hr.r | (hr.g << 8) | (hr.b << 16) | (ha << 24);
  if (kind == 3u) {
    if (ha != 0u) { top = hpx; talpha = ha; }
    else { top = second; top_id = second_id; kind = 0u; talpha = 0u; }
  } else if (second_id == 1u && ha != 0u) second = hpx;
  uint bldcnt = r0 & 0xFFFFu, eva = r1 & 0x1Fu, evb = (r1 >> 8) & 0x1Fu, evy = (r1 >> 16) & 0x1Fu;
  uint effect = (bldcnt >> 6) & 3u;
  uint t2 = second_id << 8;
  uint o = top & 0xFFFFFFu;
  if ((kind == 1u || kind == 2u) && (bldcnt & t2) != 0u) {
    uint ea = kind == 2u ? talpha : eva, eb = kind == 2u ? 16u - ea : evb;
    o = blend(top, second, ea, eb);
  } else if (kind == 3u && (bldcnt & t2) != 0u) {
    o = blend_3d(top, second);
  } else if ((bldcnt & top_id) != 0u && (win & 0x20u) != 0u) {
    if (effect == 1u) { if ((bldcnt & t2) != 0u) o = blend(top, second, eva, evb); }
    else if (effect == 2u) o = brighten(top, evy, 8u);
    else if (effect == 3u) o = darken(top, evy, 7u);
  }
  o_col = finish(o, u_mode == 1 ? 0u : (r0 >> 16));
}
)";

} // namespace ds::sdl::hires_glsl
