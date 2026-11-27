// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "frontend/sdl/gl_hires.h"

#if !DSPERATE_GLES
namespace ds::sdl {
struct GlHires::Impl {};
GlHires::GlHires() = default;
GlHires::~GlHires() = default;
bool GlHires::init(u32, std::string* why) { if (why) *why = "built without GLES"; return false; }
unsigned GlHires::render(const gpu::Renderer3D::DisplayList&, const std::vector<u32>&, u32, u64, const gpu::Engine2D::HiresLine*, Output) { return 0; }
void GlHires::stage_lines(const gpu::Engine2D::HiresLine*) {}
bool GlHires::draw_staged_3d(const gpu::Renderer3D::DisplayList&, const std::vector<u32>&, u32, u64) { return false; }
unsigned GlHires::composite_staged(Output) { return 0; }
void GlHires::finish_staged() {}
void GlHires::mark_frame_end() {}
int GlHires::frame_end_passed(bool, s64) { return -1; }
} // namespace ds::sdl
#else
#include "frontend/sdl/debug_options.h"
#include "frontend/sdl/gl_hires_shaders.h"
#include "frontend/sdl/gl_util.h"

#include <GLES2/gl2ext.h>   // EXT_disjoint_timer_query's GL_TIME_ELAPSED_EXT

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ds::sdl {

namespace {

using gpu::vk::GpuPoly;
using gpu::vk::GpuVert;
using HiresLine = gpu::Engine2D::HiresLine;

constexpr u32 kArenaWords = 2u << 20;   // Renderer3D's display arena, 8 MB
constexpr int kSets = 3;                // per-render inputs in a ring (Impl::Set)
constexpr int kOutputs = 6;             // composited pictures in a ring (render())
constexpr size_t kMaxIndices = DS_MAX_VERTS * 3;   // max fan triangles (2*nverts-4 <= 3*nverts)

// Compact 32-byte indexed vertex (was 60 bytes unindexed).
struct Vtx {
  float pos[4];   // clip space (x*w, y*w, z_ndc*w, w)
  u32   rgb;      // r9 | (g9 << 10) | (b9 << 20)
  s16   st[2];    // 12.4 texcoords
  u32   attr;     // POLYGON_ATTR
  u32   tex_pk;   // tex_offset(21) | sw(3) | sh(3) | wrap(4) | textured(1)
};
static_assert(sizeof(Vtx) == 32, "Vtx must stay 32 bytes");

// Shared std140 UBO layout matching kFrameUBO in gl_hires_shaders.h.
struct FrameUbo {
  u32 ctrl[4];        // dispcnt, alpha_ref, fog_color (rgb666|a5<<24), fog_offset
  u32 fog_cfg[4];     // fog_shift, fog_alpha, unused, has_bright
  float depth_cfg[4]; // wscale (0 on Z-buffer), 0, 0, 0
  u32 toon[32];       // 8 x uvec4, pre-expanded rgb666
  u32 edge[8];        // 2 x uvec4, pre-expanded rgb666
  u32 density[36];    // 9 x uvec4 (34 entries + 2 pad)
};
static_assert(sizeof(FrameUbo) == 352, "FrameUbo std140 layout");

inline u32 c15_to_6(u32 c, u32 shift) {
  const u32 v = (shift == 0u ? (c << 1) : (c >> shift)) & 0x3Eu;
  return v ? v + 1u : 0u;
}
inline u32 pack_rgb666_8(u32 c15) {
  return c15_to_6(c15, 0u) | (c15_to_6(c15, 4u) << 8) | (c15_to_6(c15, 9u) << 16);
}
// Arena texel word: r6(0..5) | g6(6..11) | b6(12..17) | a5(18..22).
inline u32 pack_arena_texel(u32 w) {
  const u32 c = w & 0xFFFFu;
  const u32 a = (w >> 16) & 0x1Fu;
  return c15_to_6(c, 0u) | (c15_to_6(c, 4u) << 6) | (c15_to_6(c, 9u) << 12) | (a << 18);
}

// What a coalesced run of polygons is drawn with.
struct RunKey {
  enum class Kind : u8 { OpaqueEarly, OpaqueAlpha, Translucent, Split, ShadowMask, Shadow };
  Kind kind = Kind::OpaqueEarly;
  bool depth_write = false;   // POLYGON_ATTR bit 11 (translucent depth update)
  bool restart = false;       // a shadow mask after anything else: clear stencil bit 7
  u8   stencil_id = 0;        // 0..63 polygon id (opaque: only non-zero when used by a shadow)
  bool operator==(const RunKey& o) const {
    return kind == o.kind && depth_write == o.depth_write && restart == o.restart && stencil_id == o.stencil_id;
  }
  bool operator!=(const RunKey& o) const { return !(*this == o); }
};

struct Run {
  u32 first;   // first index in ibo
  u32 mid;     // Split run: first index of blended half (opaque is [first, mid), blended is [mid, next.first))
  RunKey key;
};

struct Fans {
  u32 total_verts = 0, total_indices = 0;
  bool has_translucent = false, has_shadow = false;
  bool shadow_id_used[64] = {};
  float wscale = 0.f;   // > 0 on W-buffer frames, 0 on Z-buffer frames
  std::vector<Run> runs;
};

// Raster shader variants:
//   [0]: opaque_early (no discard, early_fragment_tests)
//   [1]: opaque_alpha (discard a <= alpha_ref)
//   [2]: split_opq    (discard a != 31 || a <= alpha_ref)
//   x2 for WANT_ID (0: plain fbo3d, 1: with id3d attachment)
// Plus translucent-only variants (never write o_id):
//   prog_trans       (discard a <= alpha_ref)
//   prog_split_trans (discard a <= alpha_ref || a == 31)
// Plus prog_null (shadow mask / shadow stencil prep).
enum RasterProg : int { kRpEarly = 0, kRpAlpha = 1, kRpSplitOpq = 2 };

struct CompositeProgram {
  GLuint prog = 0;
  GLint mode = -1;
  int last_mode = -1;
};

// hires-stats: the present thread's CPU time per section of a render,
// printed every 120 renders.
struct CpuTimes {
  enum Section { kArena, kFans, kVertices, kTailCalls, kLines, kCompositeCalls, kCount };
  using clock = std::chrono::steady_clock;
  double ms[kCount] = {};
  u32 renders = 0;
  void add(Section s, clock::time_point a, clock::time_point b) { ms[s] += std::chrono::duration<double, std::milli>(b - a).count(); }
  void report(size_t verts, size_t runs) {
    if (renders < 120) return;
    std::fprintf(stderr, "hires3d cpu ms/render: arena %.2f, fans %.2f, vbo %.2f, raster calls %.2f, planes %.2f, composite calls %.2f (%zu verts, %zu runs)\n",
                 ms[kArena] / renders, ms[kFans] / renders, ms[kVertices] / renders, ms[kTailCalls] / renders, ms[kLines] / renders, ms[kCompositeCalls] / renders, verts, runs);
    for (double& x : ms) x = 0;
    renders = 0;
  }
};

// hires-stages: GPU time per section through EXT_disjoint_timer_query.
class GpuStages {
public:
  enum Section { kPrepass, kResolve, kTail, kEnd3d, kComposite, kLinesUpload, kCount };
  void next_render() {
    if (!made_) {
      made_ = true;
      get_ = gl::proc<GetQuery>("glGetQueryObjectui64vEXT");
      for (auto& r : q_) glGenQueries(kCount, r);
    }
    ++renders_;
    if (renders_ <= 3 || !get_) return;
    const u32 old = (renders_ - 3) % 4;
    for (int k = 0; k < kCount; ++k) { GLuint64 ns = 0; get_(q_[old][k], GL_QUERY_RESULT, &ns); ms_[k] += ns / 1e6; }
    if (++summed_ < 120) return;
    std::fprintf(stderr, "gpu ms: opaque %.2f, (unused) %.2f, tail %.2f, end of 3d %.2f, composite %.2f, planes upload %.2f\n",
                 ms_[kPrepass] / summed_, ms_[kResolve] / summed_, ms_[kTail] / summed_, ms_[kEnd3d] / summed_, ms_[kComposite] / summed_, ms_[kLinesUpload] / summed_);
    for (double& x : ms_) x = 0;
    summed_ = 0;
  }
  void begin(int s) {
    if (running_ >= 0) glEndQuery(GL_TIME_ELAPSED_EXT);
    running_ = s;
    if (s >= 0) glBeginQuery(GL_TIME_ELAPSED_EXT, q_[renders_ % 4][s]);
  }

private:
  using GetQuery = void (*)(GLuint, GLenum, GLuint64*);
  bool made_ = false;
  GetQuery get_ = nullptr;
  GLuint q_[4][kCount] = {};
  u32 renders_ = 0, summed_ = 0;
  double ms_[kCount] = {};
  int running_ = -1;
};

} // namespace

struct GlHires::Impl {
  u32 S = 2;
  GLsizei W = 512, H = 384;

  // Programs.
  GLuint rp_opq[2][3] = {};        // [want_id][kRpEarly / kRpAlpha / kRpSplitOpq]
  GLuint rp_trans = 0;             // blended translucent & shadow (no o_id)
  GLuint rp_split_trans = 0;       // blended half of split alpha-31 run (no o_id)
  GLuint rp_null = 0;              // shadow mask & shadow stencil prep (ZS only)
  // Composite programs indexed by [edge_on | (fog_on << 1)] (0..3):
  //   fast_nd: pass 1 without discard (used when no line needs pass 2)
  //   fast:    pass 1 with discard for class-2 pixels
  //   full:    pass 2 for class-2 pixels
  CompositeProgram fast_nd[4], fast[4], full[4];
  using ColorMaski = void (*)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean);
  ColorMaski color_maski = nullptr;

  // The 3D layer at S x: two FBOs so frames without edge marking/fog never
  // attach or allocate tile memory for id3d.
  GLuint fbo3d_plain = 0, fbo3d_id = 0;
  GLuint col3d = 0, id3d = 0, dep3d = 0;

  // The texture arena (pre-converted RGB666+A5), as far as uploaded.
  GLuint arena = 0;
  u32 arena_up = 0;
  u64 arena_epoch = ~0ull;
  std::vector<u32> arena_conv;

  // Composited pictures, a ring, sharing one depth buffer (used only when pass 2 runs).
  GLuint fbo_out[kOutputs] = {}, out[kOutputs] = {}, dep_out = 0;
  int slot = 0;
  GLuint vao_empty = 0;

  // Ring of per-frame GPU input sets, each guarded by one fence.
  struct Set {
    GLuint lines = 0, ubo = 0, vao = 0, vbo = 0, ibo = 0;
    GLsync fence = nullptr;
    size_t vbo_cap = 0, ibo_cap = 0;
  };
  Set sets[kSets];
  int set_k = 0;
  bool set_acquired = false;   // stage_lines() already advanced and fenced set_k for this frame

  // Staging scratch for split-run blended indices (small: u16 indices only)
  // and fallback host vectors when glMapBufferRange returns null.
  Fans fans;
  std::vector<u16> ib_late;
  std::vector<Vtx> vb_fallback;
  std::vector<u16> ib_fallback;

  // State left by stage_lines() and draw3d() for composite().
  bool lines_full = false, lines_bright = false, lines_staged = false;
  GLuint layer3d = 0;
  bool edge_on = false, fog_on = false, fog_alpha = false;
  gpu::vk::GpuPost post{};
  FrameUbo ubo_data{};

  // Debugging (debug_options.h).
  const bool stats = debug::options().hires_stats;
  const bool stages_on = debug::options().hires_stages;
  CpuTimes cpu;
  GpuStages gpu;
  u32 renders = 0, renders_1x_nolist = 0, renders_1x_stale = 0;
  bool benching = false;
  GLsync frame_end = nullptr;
  std::chrono::steady_clock::time_point frame_end_at;
  void stage(int s) { if (stages_on) gpu.begin(s); }

  ~Impl() {
    if (frame_end) glDeleteSync(frame_end);
    for (Set& st : sets) {
      if (st.lines) glDeleteBuffers(1, &st.lines);
      if (st.ubo) glDeleteBuffers(1, &st.ubo);
      if (st.fence) glDeleteSync(st.fence);
      if (st.vbo) glDeleteBuffers(1, &st.vbo);
      if (st.ibo) glDeleteBuffers(1, &st.ibo);
      if (st.vao) glDeleteVertexArrays(1, &st.vao);
    }
    glDeleteTextures(kOutputs, out);
    glDeleteFramebuffers(kOutputs, fbo_out);
    if (dep_out) glDeleteRenderbuffers(1, &dep_out);
    if (arena) glDeleteBuffers(1, &arena);
    for (GLuint t : {col3d, id3d, dep3d}) if (t) glDeleteTextures(1, &t);
    for (GLuint f : {fbo3d_plain, fbo3d_id}) if (f) glDeleteFramebuffers(1, &f);
    if (vao_empty) glDeleteVertexArrays(1, &vao_empty);
    for (int id = 0; id < 2; ++id) for (int k = 0; k < 3; ++k) if (rp_opq[id][k]) glDeleteProgram(rp_opq[id][k]);
    for (GLuint p : {rp_trans, rp_split_trans, rp_null}) if (p) glDeleteProgram(p);
    for (int v = 0; v < 4; ++v) {
      if (fast_nd[v].prog) glDeleteProgram(fast_nd[v].prog);
      if (fast[v].prog) glDeleteProgram(fast[v].prog);
      if (full[v].prog) glDeleteProgram(full[v].prog);
    }
  }

  bool build_programs(std::string* why);
  bool build_targets(std::string* why);
  void build_sets();
  void warm();
  void acquire_set();
  void release_set();
  // draw3d's stages.
  void upload_arena(const std::vector<u32>& words, u32 top, u64 epoch);
  void build_and_upload_fans(const gpu::Renderer3D::DisplayList& dl, bool wbuf);
  void upload_ubo(const gpu::Renderer3D::DisplayList& dl, bool wbuf);
  void draw_3d_pass(const gpu::Renderer3D::DisplayList& dl, bool wbuf, bool want_id, u32 skip_mask);
  // composite's.
  void upload_lines(const HiresLine* lines, bool skip_full);
  void draw_composite(Output output, bool full_pass, bool skip);
};

GlHires::GlHires() = default;
GlHires::~GlHires() = default;

void GlHires::mark_frame_end() {
  if (!d_) return;
  if (d_->frame_end) glDeleteSync(d_->frame_end);
  d_->frame_end = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  d_->frame_end_at = std::chrono::steady_clock::now();
  glFlush();   // so the fence is on its way: an unflushed one never signals
}

int GlHires::frame_end_passed(bool take, s64 within_ns) {
  if (!d_ || !d_->frame_end) return -1;
  const s64 left = within_ns - std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - d_->frame_end_at).count();
  const GLenum r = glClientWaitSync(d_->frame_end, 0, left > 0 ? static_cast<GLuint64>(left) : 0);
  const bool passed = r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED;
  if (passed || take) { glDeleteSync(d_->frame_end); d_->frame_end = nullptr; }
  return passed ? 1 : 0;
}

// ---- setup ----

bool GlHires::Impl::build_programs(std::string* why) {
  using namespace hires_glsl;
  const std::string ver = "#version 310 es\n";
  const std::string ubo = kFrameUBO;
  auto build_raster = [&](const std::string& defs) {
    return gl::program(kRasterVS, (ver + defs + ubo + kRasterFS).c_str(), why);
  };
  static const char* const opq_defs[3] = {"#define EARLY_Z 1\n", "", "#define SPLIT_OPQ 1\n"};
  for (int want_id = 0; want_id < 2; ++want_id) {
    const std::string id_def = want_id ? "#define WANT_ID 1\n" : "";
    for (int k = 0; k < 3; ++k) {
      rp_opq[want_id][k] = build_raster(id_def + opq_defs[k]);
      if (!rp_opq[want_id][k]) return false;
    }
  }
  rp_trans = build_raster("");
  rp_split_trans = build_raster("#define SPLIT_TRANS 1\n");
  rp_null = gl::program(kPosVS, kNullFS, why);
  if (!rp_trans || !rp_split_trans || !rp_null) return false;

  // Composite variants: 4 feature combinations (plain, edge, fog, edge+fog)
  // x 3 pass roles (fast no-discard, fast with discard, full pass 2).
  const std::string base_defs = ver + "#define SCALE " + std::to_string(S) + "\n#define LINE_WORDS " + std::to_string(sizeof(HiresLine) / 4) + "\n";
  for (int v = 0; v < 4; ++v) {
    std::string fdefs = base_defs;
    if (v & 1) fdefs += "#define EDGE_ON 1\n";
    if (v & 2) fdefs += "#define FOG_ON 1\n";
    const std::string common = ubo + kLinePlanes + kLayer3D;
    auto make_comp = [&](CompositeProgram& cp, const std::string& extra, const char* body) {
      cp.prog = gl::program(kFullVS, (fdefs + extra + common + body).c_str(), why);
      if (!cp.prog) return false;
      cp.mode = glGetUniformLocation(cp.prog, "u_mode");
      cp.last_mode = -1;
      glUseProgram(cp.prog);
      glUniform1i(glGetUniformLocation(cp.prog, "u_3d"), 0);
      if (v & 3) {
        glUniform1i(glGetUniformLocation(cp.prog, "u_id"), 1);
        glUniform1i(glGetUniformLocation(cp.prog, "u_depth"), 2);
      }
      return true;
    };
    if (!make_comp(fast_nd[v], "#define NO_DISCARD 1\n", kFastMain)) return false;
    if (!make_comp(fast[v], "", kFastMain)) return false;
    if (!make_comp(full[v], "", kCompositeMain)) return false;
  }
  const char* ext = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  if (ext && (std::strstr(ext, "GL_OES_draw_buffers_indexed") || std::strstr(ext, "GL_EXT_draw_buffers_indexed"))) {
    color_maski = gl::proc<ColorMaski>("glColorMaskiOES");
    if (!color_maski) color_maski = gl::proc<ColorMaski>("glColorMaskiEXT");
  }
  glUseProgram(0);
  return true;
}

bool GlHires::Impl::build_targets(std::string* why) {
  auto complete = [&](const char* what) {
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
    if (why) *why = std::string(what) + " framebuffer incomplete";
    return false;
  };
  glGenBuffers(1, &arena);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, arena);
  glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kArenaWords) * 4, nullptr, GL_STATIC_DRAW);

  // Depth as FP32 + 8-bit stencil: linear Z on Z-buffer frames, reversed-Z
  // wscale/w on W-buffer frames (full 24-bit mantissa precision at all W).
  col3d = gl::texture(GL_RGBA8, W, H);
  dep3d = gl::texture(GL_DEPTH32F_STENCIL8, W, H);
  id3d = gl::texture(GL_R8UI, W, H);

  glGenFramebuffers(1, &fbo3d_plain);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo3d_plain);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, col3d, 0);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dep3d, 0);
  if (!complete("3D plain")) return false;

  const GLenum two[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
  glGenFramebuffers(1, &fbo3d_id);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo3d_id);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, col3d, 0);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, id3d, 0);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dep3d, 0);
  glDrawBuffers(2, two);
  if (!complete("3D id")) return false;

  glGenRenderbuffers(1, &dep_out);
  glBindRenderbuffer(GL_RENDERBUFFER, dep_out);
  glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, W, H);
  for (int i = 0; i < kOutputs; ++i) {
    out[i] = gl::texture(GL_RGBA8, W, H);
    glGenFramebuffers(1, &fbo_out[i]);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_out[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out[i], 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, dep_out);
    if (!complete("output")) return false;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  return true;
}

void GlHires::Impl::build_sets() {
  glGenVertexArrays(1, &vao_empty);
  auto at = [](size_t off) { return reinterpret_cast<void*>(off); };
  const size_t init_vb = static_cast<size_t>(DS_MAX_VERTS) * sizeof(Vtx);
  const size_t init_ib = kMaxIndices * sizeof(u16);
  for (Set& st : sets) {
    glGenBuffers(1, &st.lines);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, st.lines);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 192 * sizeof(HiresLine), nullptr, GL_DYNAMIC_DRAW);

    glGenBuffers(1, &st.ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, st.ubo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(FrameUbo), nullptr, GL_DYNAMIC_DRAW);

    glGenVertexArrays(1, &st.vao);
    glBindVertexArray(st.vao);
    glGenBuffers(1, &st.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, st.vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(init_vb), nullptr, GL_STREAM_DRAW);
    st.vbo_cap = init_vb;

    glGenBuffers(1, &st.ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, st.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(init_ib), nullptr, GL_STREAM_DRAW);
    st.ibo_cap = init_ib;

    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Vtx), at(offsetof(Vtx, pos)));
    glEnableVertexAttribArray(1); glVertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(Vtx), at(offsetof(Vtx, rgb)));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_SHORT, GL_FALSE, sizeof(Vtx), at(offsetof(Vtx, st)));
    glEnableVertexAttribArray(3); glVertexAttribIPointer(3, 2, GL_UNSIGNED_INT, sizeof(Vtx), at(offsetof(Vtx, attr)));
  }
  glBindVertexArray(0);
}

// Pre-warm Mali-G52 blend/FBO shader variants at startup (0-area degenerate
// triangles) so Panfrost compiles them once instead of stalling mid-game.
void GlHires::Impl::warm() {
  Set& st = sets[0];
  Vtx zero_v[3] = {};
  const u16 zero_i[3] = {0, 0, 0};
  const FrameUbo zero_ubo{};
  glBindBuffer(GL_UNIFORM_BUFFER, st.ubo);
  glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(zero_ubo), &zero_ubo);
  glBindBufferBase(GL_UNIFORM_BUFFER, 0, st.ubo);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, arena);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, st.lines);
  glBindVertexArray(st.vao);
  glBindBuffer(GL_ARRAY_BUFFER, st.vbo);
  glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(zero_v), zero_v);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, st.ibo);
  glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, sizeof(zero_i), zero_i);
  glViewport(0, 0, 1, 1);
  glDisable(GL_SCISSOR_TEST);
  glEnable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  for (int want_id = 0; want_id < 2; ++want_id) {
    glBindFramebuffer(GL_FRAMEBUFFER, want_id ? fbo3d_id : fbo3d_plain);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    for (int k = 0; k < 3; ++k) {
      glUseProgram(rp_opq[want_id][k]);
      glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, nullptr);
    }
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
    if (want_id && color_maski) color_maski(1, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDepthMask(GL_FALSE);
    for (GLuint p : {rp_trans, rp_split_trans}) {
      glUseProgram(p);
      glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, nullptr);
    }
    if (want_id && color_maski) color_maski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_BLEND);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glUseProgram(rp_null);
    glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, nullptr);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  }
  glDisable(GL_DEPTH_TEST);
  glDepthMask(GL_TRUE);
  glBindVertexArray(0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glUseProgram(0);
}

bool GlHires::init(u32 scale, std::string* why) {
  d_ = std::make_unique<Impl>();
  Impl& d = *d_;
  d.S = scale_ = std::clamp(scale, 2u, 4u);
  d.W = static_cast<GLsizei>(256 * d.S);
  d.H = static_cast<GLsizei>(192 * d.S);
  if (!d.build_programs(why) || !d.build_targets(why)) return false;
  d.build_sets();
  d.warm();
  if (glGetError() != GL_NO_ERROR) { if (why) *why = "GL error during setup"; return false; }
  return true;
}

// ---- ring set lifecycle ----

void GlHires::Impl::acquire_set() {
  if (set_acquired) return;
  set_k = (set_k + 1) % kSets;
  Set& st = sets[set_k];
  if (st.fence) {
    glClientWaitSync(st.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100'000'000);
    glDeleteSync(st.fence);
    st.fence = nullptr;
  }
  set_acquired = true;
}

void GlHires::Impl::release_set() {
  if (!set_acquired) return;
  sets[set_k].fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  set_acquired = false;
  lines_staged = false;
}

// ---- a render ----

void GlHires::stage_lines(const HiresLine* lines) {
  if (!d_ || !lines) return;
  Impl& d = *d_;
  d.acquire_set();
  const auto t0 = CpuTimes::clock::now();
  d.stage(GpuStages::kLinesUpload);
  d.upload_lines(lines, (skip_ & kComposite) != 0);
  d.stage(-1);
  if (d.stats) d.cpu.add(CpuTimes::kLines, t0, CpuTimes::clock::now());
  d.lines_staged = true;
}

bool GlHires::draw_staged_3d(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch) {
  if (!d_) return false;
  Impl& d = *d_;
  if (!dl.valid || dl.epoch != arena_epoch) {
    if (d.stats) {
      d.renders_1x_nolist += !dl.valid;
      d.renders_1x_stale += dl.valid && dl.epoch != arena_epoch;
      std::fprintf(stderr, "hires3d: frame drawn at 1x (%u without a list, %u stale arena)\n", d.renders_1x_nolist, d.renders_1x_stale);
    }
    return false;
  }
  return draw3d(dl, arena, arena_top, arena_epoch);
}

unsigned GlHires::composite_staged(Output output) {
  if (!d_) return 0;
  return composite(output);
}

void GlHires::finish_staged() {
  if (!d_) return;
  d_->release_set();
}

unsigned GlHires::render(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch,
                         const HiresLine* lines, Output output) {
  if (!d_) return 0;
  Impl& d = *d_;
  if (!d.benching && ++d.renders == debug::options().hires_bench_at) bench(dl, arena, arena_top, arena_epoch, lines, output);
  if (!dl.valid || dl.epoch != arena_epoch || !lines) {
    if (d.stats) {
      d.renders_1x_nolist += !dl.valid;
      d.renders_1x_stale += dl.valid && dl.epoch != arena_epoch;
      std::fprintf(stderr, "hires3d: frame drawn at 1x (%u without a list, %u stale arena)\n", d.renders_1x_nolist, d.renders_1x_stale);
    }
    return 0;
  }
  stage_lines(lines);
  if (!draw3d(dl, arena, arena_top, arena_epoch)) { d.release_set(); return 0; }
  const unsigned tex = composite(output);
  d.release_set();
  return tex;
}

// hires-bench: the frame drawn 60 times back to back per stage mask, glFinish'd.
void GlHires::bench(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch,
                    const HiresLine* lines, Output output) {
  Impl& d = *d_;
  d.benching = true;
  for (u32 mask : debug::options().hires_bench_masks) {
    skip_ = mask;
    render(dl, arena, arena_top, arena_epoch, lines, output);
    glFinish();
    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 0; k < 60; ++k) render(dl, arena, arena_top, arena_epoch, lines, output);
    glFinish();
    std::fprintf(stderr, "bench skip %u: %.2f ms a render\n", mask, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 60);
  }
  skip_ = 0;
  d.benching = false;
}

bool GlHires::draw3d(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch) {
  using clock = CpuTimes::clock;
  Impl& d = *d_;
  d.acquire_set();
  d.layer3d = 0;
  const gpu::vk::GpuFrame& f = dl.frame;
  const bool wbuf = (f.flags & DS_FF_WBUFFER) != 0;
  const bool edge_on = (f.dispcnt & 0x20u) != 0, fog_on = (f.dispcnt & 0x80u) != 0;
  const bool want_id = (edge_on || fog_on) && !(skip_ & kEdgeFog);

  const auto t0 = clock::now();
  d.upload_arena(arena, arena_top, arena_epoch);
  const auto t1 = clock::now();
  d.build_and_upload_fans(dl, wbuf);
  const auto t2 = clock::now();
  d.upload_ubo(dl, wbuf);
  const auto t3 = clock::now();

  if (d.stages_on) d.gpu.next_render();
  d.draw_3d_pass(dl, wbuf, want_id, skip_);
  d.stage(GpuStages::kEnd3d);
  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDepthMask(GL_TRUE); glDisable(GL_STENCIL_TEST);
  if (!want_id) {
    // No edge marking or fog: depth/stencil die with the pass (Mali never writes them to DRAM).
    const GLenum dead = GL_DEPTH_STENCIL_ATTACHMENT;
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &dead);
  }
  d.layer3d = d.col3d;
  d.edge_on = edge_on && !(skip_ & kEdgeFog);
  d.fog_on = fog_on && !(skip_ & kEdgeFog);
  d.fog_alpha = (f.dispcnt & 0x40u) != 0;
  d.post = dl.post;
  d.stage(-1);

  if (d.stats) {
    const auto t4 = clock::now();
    d.cpu.add(CpuTimes::kArena, t0, t1);
    d.cpu.add(CpuTimes::kFans, t1, t2);
    d.cpu.add(CpuTimes::kVertices, t2, t3);
    d.cpu.add(CpuTimes::kTailCalls, t3, t4);
    ++d.cpu.renders;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  return true;
}

// Textures new since the last frame: converted once from RGB555+A5 to
// RGB666+A5 (r6 | g6<<6 | b6<<12 | a5<<18) so fragment shaders do zero
// 5->6-bit expansion.
void GlHires::Impl::upload_arena(const std::vector<u32>& words, u32 top, u64 epoch) {
  if (arena_epoch != epoch) { arena_epoch = epoch; arena_up = 0; }
  if (top <= arena_up) return;
  const u32 count = top - arena_up;
  arena_conv.resize(count);
  const u32* src = words.data() + arena_up;
  u32* dst = arena_conv.data();
  for (u32 i = 0; i < count; ++i) dst[i] = pack_arena_texel(src[i]);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, arena);
  glBufferSubData(GL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(arena_up) * 4, static_cast<GLsizeiptr>(count) * 4, dst);
  arena_up = top;
}

// Builds compact 32-byte indexed fan geometry and coalesced state runs, writing
// directly into the ring slot's mapped VBO and IBO (zero intermediate copy).
void GlHires::Impl::build_and_upload_fans(const gpu::Renderer3D::DisplayList& dl, bool wbuf) {
  Set& st = sets[set_k];
  fans.runs.clear();
  fans.total_verts = 0;
  fans.total_indices = 0;
  fans.has_translucent = false;
  fans.has_shadow = false;
  std::memset(fans.shadow_id_used, 0, sizeof(fans.shadow_id_used));
  ib_late.clear();

  const u32 npoly = dl.npoly;
  const GpuPoly* const polys = dl.polys.data();
  const GpuVert* const verts = dl.verts.data();
  const u32 alpha_ref = dl.frame.alpha_ref;

  // Quick scan: shadow polygon IDs and W-buffer minimum Z for reversed-Z scaling.
  // Include clear_depth so fog on the rear plane never clamps wscale / clear_z.
  s32 wmin = static_cast<s32>(dl.frame.clear_depth & 0xFFFFFFu);
  for (u32 k = 0; k < npoly; ++k) {
    const GpuPoly& p = polys[k];
    if (p.nverts < 3) continue;
    if (p.flags & DS_PF_SHADOW) {
      fans.has_shadow = true;
      fans.shadow_id_used[(p.attr >> 24) & 0x3Fu] = true;
    } else if (p.flags & (DS_PF_SHADOW_MASK | DS_PF_TRANSLUCENT)) {
      fans.has_translucent = true;
    }
    if (wbuf) {
      const GpuVert* pv = verts + p.first_vert;
      for (u32 i = 0; i < p.nverts; ++i) wmin = std::min(wmin, pv[i].z);
    }
  }
  const float wscale = wbuf ? std::max(1.f, static_cast<float>(std::clamp(wmin, 1, 16777215)) - 300.f) : 0.f;
  fans.wscale = wscale;

  glBindVertexArray(st.vao);
  glBindBuffer(GL_ARRAY_BUFFER, st.vbo);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, st.ibo);
  Vtx* vmap = static_cast<Vtx*>(glMapBufferRange(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(st.vbo_cap), GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT));
  u16* imap = static_cast<u16*>(glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(st.ibo_cap), GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT));
  const bool mapped_v = vmap != nullptr, mapped_i = imap != nullptr;
  if (!mapped_v) { vb_fallback.resize(DS_MAX_VERTS); vmap = vb_fallback.data(); }
  if (!mapped_i) { ib_fallback.resize(kMaxIndices); imap = ib_fallback.data(); }

  u32 nv = 0, ni = 0;
  const u32 max_v = static_cast<u32>(st.vbo_cap / sizeof(Vtx));
  const u32 max_i = static_cast<u32>(st.ibo_cap / sizeof(u16));

  auto flush_split = [&] {
    if (!fans.runs.empty() && fans.runs.back().key.kind == RunKey::Kind::Split) {
      fans.runs.back().mid = ni;
      const u32 nlate = static_cast<u32>(ib_late.size());
      if (nlate && ni + nlate <= max_i) {
        std::memcpy(imap + ni, ib_late.data(), nlate * sizeof(u16));
        ni += nlate;
      }
      ib_late.clear();
    }
  };
  auto start_run = [&](const RunKey& key) {
    flush_split();
    fans.runs.push_back(Run{ni, 0, key});
  };
  auto join = [&](const RunKey& key) {
    if (fans.runs.empty() || fans.runs.back().key != key) start_run(key);
  };

  auto emit_verts = [&](const GpuPoly& p) -> u32 {
    const u32 base = nv;
    if (base + p.nverts > max_v) return ~0u;
    const bool zero_w = p.xmax == p.xmin, zero_h = p.ybot == p.ytop;
    const bool depth_eq = (p.attr & 0x4000u) != 0;
    const u32 tex_pk = (p.tex_offset & 0x1FFFFFu)
                     | (((p.texparam >> 20) & 7u) << 21)
                     | (((p.texparam >> 23) & 7u) << 24)
                     | (((p.texparam >> 16) & 0xFu) << 27)
                     | ((p.flags & DS_PF_TEXTURED) ? 0x80000000u : 0u);
    const GpuVert* pv = verts + p.first_vert;
    Vtx* dst = vmap + base;
    for (u32 vi = 0; vi < p.nverts; ++vi) {
      const GpuVert& vt = pv[vi];
      const float w = std::max(static_cast<float>(vt.w), 1.f);
      const float ox = (zero_w && (vi == 1 || vi == 2)) ? 1.f : 0.f;
      const float oy = (zero_h && (vi == 1 || vi == 2)) ? 1.f : 0.f;
      const float x = (static_cast<float>(vt.sx) + ox) * (2.f / 256.f) - 1.f;
      const float y = (static_cast<float>(vt.sy) + oy) * (2.f / 192.f) - 1.f;
      float zc;
      if (wbuf) {
        const float z = std::clamp(static_cast<float>(vt.z), 1.f, 16777215.f);
        float inv = wscale / z;
        if (depth_eq) {
          const float zp = std::max(z - 255.f, 1.f);
          inv = std::min(1.f, std::max(wscale / zp, inv * (1.f + 1e-6f) + 1e-7f));
        }
        zc = (inv * 2.f - 1.f) * w;
      } else {
        float z = std::clamp(static_cast<float>(vt.z), 0.f, 16777215.f);
        if (depth_eq) z = std::max(z - 512.f, 0.f);
        zc = (z * (2.f / 16777216.f) - 1.f) * w;
      }
      Vtx& o = dst[vi];
      o.pos[0] = x * w; o.pos[1] = y * w; o.pos[2] = zc; o.pos[3] = w;
      const u32 r = static_cast<u32>(std::clamp(vt.r, 0, 511));
      const u32 g = static_cast<u32>(std::clamp(vt.g, 0, 511));
      const u32 b = static_cast<u32>(std::clamp(vt.b, 0, 511));
      o.rgb = r | (g << 10) | (b << 20);
      o.st[0] = static_cast<s16>(std::clamp(vt.s, -32768, 32767));
      o.st[1] = static_cast<s16>(std::clamp(vt.t, -32768, 32767));
      o.attr = p.attr;
      o.tex_pk = tex_pk;
    }
    nv += p.nverts;
    return base;
  };
  auto emit_fan_idx = [&](u32 base, u32 nverts) {
    const u32 need = (nverts - 2u) * 3u;
    if (ni + need > max_i) return;
    u16* out = imap + ni;
    const u16 b0 = static_cast<u16>(base);
    for (u32 t = 1; t + 1 < nverts; ++t) {
      *out++ = b0;
      *out++ = static_cast<u16>(base + t);
      *out++ = static_cast<u16>(base + t + 1);
    }
    ni += need;
  };
  auto emit_fan_late = [&](u32 base, u32 nverts) {
    const u16 b0 = static_cast<u16>(base);
    for (u32 t = 1; t + 1 < nverts; ++t) {
      ib_late.push_back(b0);
      ib_late.push_back(static_cast<u16>(base + t));
      ib_late.push_back(static_cast<u16>(base + t + 1));
    }
  };

  bool last_mask = false;
  bool any_really_translucent = false;
  for (u32 k = 0; k < npoly; ++k) {
    const GpuPoly& p = polys[k];
    if (p.nverts < 3) continue;
    const u32 polyalpha = (p.attr >> 16) & 0x1Fu;
    const u8 id = static_cast<u8>((p.attr >> 24) & 0x3Fu);

    if (p.flags & DS_PF_SHADOW_MASK) {
      if ((polyalpha ? polyalpha : 31u) <= alpha_ref) continue;
      RunKey key;
      key.kind = RunKey::Kind::ShadowMask;
      key.restart = !last_mask;
      if (key.restart) start_run(key); else join(key);
      last_mask = true;
      const u32 base = emit_verts(p);
      if (base != ~0u) emit_fan_idx(base, p.nverts);
      continue;
    }
    last_mask = false;

    if (p.flags & DS_PF_SHADOW) {
      if (polyalpha > 0 && polyalpha <= alpha_ref) continue;
      RunKey key;
      key.kind = RunKey::Kind::Shadow;
      key.depth_write = (p.attr & (1u << 11)) != 0;
      key.stencil_id = id;
      join(key);
      const u32 base = emit_verts(p);
      if (base != ~0u) emit_fan_idx(base, p.nverts);
      continue;
    }

    // Non-shadow polygon: alpha is always <= polyalpha (for polyalpha > 0).
    if (polyalpha <= alpha_ref) continue;
    const bool textured = (p.flags & DS_PF_TEXTURED) != 0;
    const bool fixed = !textured || (((p.attr >> 4) & 1u) != 0);
    const bool tr = (p.flags & DS_PF_TRANSLUCENT) != 0;
    const bool dw = (p.attr & (1u << 11)) != 0;

    if (tr && polyalpha == 31u) {
      const bool has_full = fixed || (p.flags & DS_PF_TEX_FULL) != 0;
      const bool has_partial = !fixed && (p.flags & DS_PF_TEX_PARTIAL) != 0;
      if (!has_full && !has_partial) continue;
      if (has_full && !has_partial) {
        // Purely opaque A3I5/A5I3 or decal polygon: promote to Opaque run!
        const bool alpha_test = !fixed && (p.flags & DS_PF_TEX_ALPHA) != 0;
        RunKey key;
        key.kind = alpha_test ? RunKey::Kind::OpaqueAlpha : RunKey::Kind::OpaqueEarly;
        key.stencil_id = (fans.has_shadow && fans.shadow_id_used[id]) ? id : 0;
        join(key);
        const u32 base = emit_verts(p);
        if (base != ~0u) emit_fan_idx(base, p.nverts);
        continue;
      }
      any_really_translucent = true;
      if (!has_full && has_partial) {
        RunKey key;
        key.kind = RunKey::Kind::Translucent;
        key.depth_write = dw;
        key.stencil_id = id;
        join(key);
        const u32 base = emit_verts(p);
        if (base != ~0u) emit_fan_idx(base, p.nverts);
        continue;
      }
      // Split polygon (both alpha-31 and partial-alpha texels): vertices written ONCE!
      RunKey key;
      key.kind = RunKey::Kind::Split;
      key.depth_write = dw;
      key.stencil_id = id;
      join(key);
      const u32 base = emit_verts(p);
      if (base != ~0u) {
        emit_fan_idx(base, p.nverts);
        emit_fan_late(base, p.nverts);
      }
      continue;
    }

    if (tr) {
      any_really_translucent = true;
      RunKey key;
      key.kind = RunKey::Kind::Translucent;
      key.depth_write = dw;
      key.stencil_id = id;
      join(key);
      const u32 base = emit_verts(p);
      if (base != ~0u) emit_fan_idx(base, p.nverts);
      continue;
    }

    // Opaque polygon.
    const bool alpha_test = !fixed && (p.flags & DS_PF_TEX_ALPHA) != 0;
    RunKey key;
    key.kind = alpha_test ? RunKey::Kind::OpaqueAlpha : RunKey::Kind::OpaqueEarly;
    key.stencil_id = (fans.has_shadow && fans.shadow_id_used[id]) ? id : 0;
    join(key);
    const u32 base = emit_verts(p);
    if (base != ~0u) emit_fan_idx(base, p.nverts);
  }
  flush_split();
  fans.has_translucent = any_really_translucent;
  fans.total_verts = nv;
  fans.total_indices = ni;

  if (mapped_v) glUnmapBuffer(GL_ARRAY_BUFFER);
  else if (nv) glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(nv * sizeof(Vtx)), vb_fallback.data());
  if (mapped_i) glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
  else if (ni) glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(ni * sizeof(u16)), ib_fallback.data());
}

void GlHires::Impl::upload_ubo(const gpu::Renderer3D::DisplayList& dl, bool wbuf) {
  const gpu::vk::GpuFrame& f = dl.frame;
  const gpu::vk::GpuPost& p = dl.post;
  FrameUbo& u = ubo_data;
  u.ctrl[0] = f.dispcnt;
  u.ctrl[1] = f.alpha_ref;
  u.ctrl[2] = pack_rgb666_8(p.fog_color & 0x7FFFu) | (((p.fog_color >> 16) & 0x1Fu) << 24);
  u.ctrl[3] = p.fog_offset;
  u.fog_cfg[0] = p.fog_shift;
  u.fog_cfg[1] = (f.dispcnt & 0x40u) ? 1u : 0u;
  u.fog_cfg[2] = 0u;
  u.fog_cfg[3] = lines_bright ? 1u : 0u;
  u.depth_cfg[0] = wbuf ? fans.wscale : 0.f;
  u.depth_cfg[1] = u.depth_cfg[2] = u.depth_cfg[3] = 0.f;
  for (int i = 0; i < 32; ++i) u.toon[i] = pack_rgb666_8(p.toon[i]);
  for (int i = 0; i < 8; ++i) u.edge[i] = pack_rgb666_8(p.edge[i]);
  for (int i = 0; i < 34; ++i) u.density[i] = p.density[i];
  u.density[34] = u.density[35] = 0u;

  Set& st = sets[set_k];
  glBindBuffer(GL_UNIFORM_BUFFER, st.ubo);
  if (void* m = glMapBufferRange(GL_UNIFORM_BUFFER, 0, sizeof(FrameUbo), GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT)) {
    std::memcpy(m, &u, sizeof(FrameUbo));
    glUnmapBuffer(GL_UNIFORM_BUFFER);
  } else {
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(FrameUbo), &u);
  }
  glBindBufferBase(GL_UNIFORM_BUFFER, 0, st.ubo);
}

// Single-pass 3D rasterisation with hardware clip-space depth and pure-stencil
// translucency/shadow rules.
void GlHires::Impl::draw_3d_pass(const gpu::Renderer3D::DisplayList& dl, bool wbuf, bool want_id, u32 skip_mask) {
  const gpu::vk::GpuFrame& f = dl.frame;
  glBindFramebuffer(GL_FRAMEBUFFER, want_id ? fbo3d_id : fbo3d_plain);
  glViewport(0, 0, W, H);
  glDisable(GL_SCISSOR_TEST);
  glDepthMask(GL_TRUE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  if (want_id && color_maski) color_maski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glDisable(GL_BLEND);
  glStencilMask(0xFF);

  const u32 cc = f.clear_color, ca = (cc >> 24) & 0x1Fu;
  const GLfloat col[4] = {
    static_cast<float>(cc & 0x3Fu) / 255.f,
    static_cast<float>((cc >> 8) & 0x3Fu) / 255.f,
    static_cast<float>((cc >> 16) & 0x3Fu) / 255.f,
    ca ? static_cast<float>(std::min(255u, (ca + 1u) * 8u)) / 255.f : 0.f
  };
  glClearBufferfv(GL_COLOR, 0, col);
  if (want_id) {
    const GLuint rear_id[4] = {((f.clear_attr >> 24) & 0x3Fu) | ((f.clear_attr >> 9) & 0x40u), 0, 0, 0};
    glClearBufferuiv(GL_COLOR, 1, rear_id);
  }
  const float clear_z = static_cast<float>(f.clear_depth & 0xFFFFFFu);
  const float clear_d = wbuf ? std::min(1.f, fans.wscale / std::max(clear_z, 1.f))
                             : std::min(clear_z, 16777215.f) / 16777216.f;
  const u8 rear_st = fans.has_shadow ? static_cast<u8>((f.clear_attr >> 24) & 0x3Fu) : 0u;
  glClearBufferfi(GL_DEPTH_STENCIL, 0, clear_d, static_cast<GLint>(rear_st));

  if (fans.runs.empty()) return;

  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, arena);
  glBindVertexArray(sets[set_k].vao);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(wbuf ? GL_GREATER : GL_LESS);

  const bool use_stencil = fans.has_translucent || fans.has_shadow;
  if (use_stencil) {
    glEnable(GL_STENCIL_TEST);
    glStencilMask(0x7F);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
  } else {
    glDisable(GL_STENCIL_TEST);
  }

  // Track GL state locally to avoid redundant driver calls between runs.
  GLuint cur_prog = 0;
  bool cur_blend = false;
  bool cur_dwrite = true;
  bool cur_id_on = want_id;
  bool blend_params_set = false;
  auto use_prog = [&](GLuint p) { if (cur_prog != p) { glUseProgram(p); cur_prog = p; } };
  auto set_blend = [&](bool on) {
    if (cur_blend == on) return;
    cur_blend = on;
    if (on) {
      glEnable(GL_BLEND);
      if (!blend_params_set) {
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
        glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
        blend_params_set = true;
      }
    } else glDisable(GL_BLEND);
  };
  auto set_dwrite = [&](bool on) { if (cur_dwrite != on) { glDepthMask(on ? GL_TRUE : GL_FALSE); cur_dwrite = on; } };
  auto set_id_writes = [&](bool on) {
    if (!want_id || cur_id_on == on) return;
    cur_id_on = on;
    if (color_maski) color_maski(1, on, on, on, on);
    else {
      const GLenum b[2] = {GL_COLOR_ATTACHMENT0, on ? static_cast<GLenum>(GL_COLOR_ATTACHMENT1) : static_cast<GLenum>(GL_NONE)};
      glDrawBuffers(2, b);
    }
  };
  auto draw_idx = [](u32 i0, u32 i1) {
    if (i1 > i0) glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(i1 - i0), GL_UNSIGNED_SHORT, reinterpret_cast<void*>(static_cast<uintptr_t>(i0) * sizeof(u16)));
  };

  const int id_idx = want_id ? 1 : 0;
  const bool skip_opq = (skip_mask & (kPrepass | kResolve)) == (kPrepass | kResolve);
  const bool skip_tail = (skip_mask & kTail) != 0;
  bool in_tail_stage = false;
  stage(GpuStages::kPrepass);

  const std::vector<Run>& runs = fans.runs;
  for (size_t r = 0; r < runs.size(); ++r) {
    const Run& run = runs[r];
    const RunKey& key = run.key;
    const u32 i0 = run.first, i1 = r + 1 < runs.size() ? runs[r + 1].first : fans.total_indices;
    if (i1 <= i0) continue;

    if (key.kind == RunKey::Kind::OpaqueEarly || key.kind == RunKey::Kind::OpaqueAlpha) {
      if (skip_opq) continue;
      set_blend(false);
      set_dwrite(true);
      set_id_writes(true);
      if (use_stencil) glStencilFunc(GL_ALWAYS, static_cast<GLint>(key.stencil_id), 0x7F);
      use_prog(rp_opq[id_idx][key.kind == RunKey::Kind::OpaqueEarly ? kRpEarly : kRpAlpha]);
      draw_idx(i0, i1);
      continue;
    }

    if (!in_tail_stage) { in_tail_stage = true; stage(GpuStages::kTail); }
    if (skip_tail) continue;

    if (key.kind == RunKey::Kind::ShadowMask) {
      // Stencil-only pass (null FS): sets bit 7 where depth test fails.
      set_blend(false);
      set_dwrite(false);
      glStencilMask(0x80);
      if (key.restart) { const GLint zero = 0; glClearBufferiv(GL_STENCIL, 0, &zero); }
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glStencilFunc(GL_ALWAYS, 0x80, 0x80);
      glStencilOp(GL_KEEP, GL_REPLACE, GL_KEEP);
      use_prog(rp_null);
      draw_idx(i0, i1);
      glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
      glStencilMask(0x7F);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      if (want_id && color_maski && !cur_id_on) color_maski(1, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      continue;
    }

    if (key.kind == RunKey::Kind::Shadow) {
      const GLint id = static_cast<GLint>(key.stencil_id);
      // Step 1 (null FS): clear shadow-mask bit 7 wherever pixel has own polygon id (opaque or translucent).
      set_blend(false);
      set_dwrite(false);
      glDisable(GL_DEPTH_TEST);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glStencilMask(0x80);
      glStencilFunc(GL_EQUAL, id, 0x3F);   // ref bit 7 is 0; GL_REPLACE clears bit 7
      use_prog(rp_null);
      draw_idx(i0, i1);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      if (want_id && color_maski) { color_maski(1, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE); cur_id_on = false; }
      else set_id_writes(false);
      glEnable(GL_DEPTH_TEST);
      // Step 2: blend where bit 7 != 0 (GL_NOTEQUAL with ref bit 7 == 0), writing 0x40|id and clearing bit 7.
      set_blend(true);
      set_dwrite(key.depth_write);
      glStencilMask(0xFF);
      glStencilFunc(GL_NOTEQUAL, 0x40 | id, 0x80);
      use_prog(rp_trans);
      draw_idx(i0, i1);
      glStencilMask(0x7F);
      continue;
    }

    if (key.kind == RunKey::Kind::Split) {
      // Opaque alpha-31 pixels first (writes depth, id plane, opaque stencil).
      if (run.mid > i0) {
        set_blend(false);
        set_dwrite(true);
        set_id_writes(true);
        const GLint s_opq = (fans.has_shadow && fans.shadow_id_used[key.stencil_id]) ? static_cast<GLint>(key.stencil_id) : 0;
        glStencilFunc(GL_ALWAYS, s_opq, 0x7F);
        use_prog(rp_opq[id_idx][kRpSplitOpq]);
        draw_idx(i0, run.mid);
      }
      // Blended partial-alpha pixels second (keeps underlying id/fog, blends unless own translucent id).
      if (i1 > run.mid) {
        set_id_writes(false);
        set_blend(true);
        set_dwrite(key.depth_write);
        glStencilFunc(GL_NOTEQUAL, 0x40 | static_cast<GLint>(key.stencil_id), 0x7F);
        use_prog(rp_split_trans);
        draw_idx(run.mid, i1);
      }
      continue;
    }

    // Translucent run.
    set_id_writes(false);
    set_blend(true);
    set_dwrite(key.depth_write);
    glStencilFunc(GL_NOTEQUAL, 0x40 | static_cast<GLint>(key.stencil_id), 0x7F);
    use_prog(rp_trans);
    draw_idx(i0, i1);
  }
  set_id_writes(true);
}

unsigned GlHires::composite(Output output) {
  using clock = CpuTimes::clock;
  Impl& d = *d_;
  if (!d.layer3d) return 0;
  const auto t0 = clock::now();
  d.stage(GpuStages::kComposite);
  d.draw_composite(output, d.lines_full && !(skip_ & kComposite), (skip_ & kComposite) != 0);
  d.stage(-1);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (d.stats) {
    d.cpu.add(CpuTimes::kCompositeCalls, t0, clock::now());
    d.cpu.report(d.fans.total_verts, d.fans.runs.size());
  }
  return d.out[d.slot];
}

// Engine A's kept lines uploaded per-line into the ring slot's mapped SSBO:
// only copies `full` planes for lines with `full == true`, and only copies
// `under` + `cls` for lines with `valid == true`.
void GlHires::Impl::upload_lines(const HiresLine* lines, bool skip_full) {
  static_assert(sizeof(HiresLine) % 4 == 0 && offsetof(HiresLine, out) == 0 && offsetof(HiresLine, under) == 1024 && offsetof(HiresLine, top) == 2048 &&
                offsetof(HiresLine, second) == 3072 && offsetof(HiresLine, top_id) == 4096 && offsetof(HiresLine, top_kind) == 4352 &&
                offsetof(HiresLine, top_alpha) == 4608 && offsetof(HiresLine, second_id) == 4864 && offsetof(HiresLine, win) == 5120 &&
                offsetof(HiresLine, cls) == 5376 && offsetof(HiresLine, bldcnt) == 5632 && offsetof(HiresLine, mbright) == 5634 &&
                offsetof(HiresLine, eva) == 5636 && offsetof(HiresLine, evb) == 5637 && offsetof(HiresLine, evy) == 5638 && offsetof(HiresLine, valid) == 5639,
                "kLinePlanes' layout");
  bool any_full = false, any_bright = false;
  for (u32 y = 0; y < 192; ++y) {
    const HiresLine& h = lines[y];
    if (h.valid && h.full) any_full = true;
    const u16 mb = h.mbright;
    if (((mb >> 14) == 1u || (mb >> 14) == 2u) && (mb & 0x1Fu) != 0u) any_bright = true;
  }
  if (skip_full) any_full = false;
  lines_full = any_full;
  lines_bright = any_bright;

  Set& st = sets[set_k];
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, st.lines);
  if (u8* m = static_cast<u8*>(glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 192 * sizeof(HiresLine), GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT))) {
    constexpr size_t kOutBytes = offsetof(HiresLine, under);                         // 1024
    constexpr size_t kOutUnderBytes = offsetof(HiresLine, top);                      // 2048
    constexpr size_t kClsOff = offsetof(HiresLine, cls);                             // 5376
    constexpr size_t kRegsOff = offsetof(HiresLine, bldcnt);                         // 5632
    constexpr size_t kClsRegsBytes = offsetof(HiresLine, valid) + 1 - kClsOff;       // 264
    constexpr size_t kRegsBytes = offsetof(HiresLine, valid) + 1 - kRegsOff;         // 8
    for (u32 y = 0; y < 192; ++y) {
      const HiresLine& h = lines[y];
      u8* dst = m + y * sizeof(HiresLine);
      const u8* src = reinterpret_cast<const u8*>(&h);
      if (h.valid && h.full && !skip_full) {
        std::memcpy(dst, src, sizeof(HiresLine));
      } else if (h.valid) {
        std::memcpy(dst, src, kOutUnderBytes);
        std::memcpy(dst + kClsOff, src + kClsOff, kClsRegsBytes);
      } else {
        std::memcpy(dst, src, kOutBytes);
        std::memcpy(dst + kRegsOff, src + kRegsOff, kRegsBytes);
      }
    }
    glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
  }
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, st.lines);
}

// The composite at S x, into the ring's next picture. When no line needs pass 2,
// uses the NO_DISCARD shader and skips the depth buffer completely.
void GlHires::Impl::draw_composite(Output output, bool full_pass, bool skip) {
  slot = (slot + 1) % kOutputs;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_out[slot]);
  glViewport(0, 0, W, H);
  glBindVertexArray(vao_empty);
  glBindBufferBase(GL_UNIFORM_BUFFER, 0, sets[set_k].ubo);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, sets[set_k].lines);
  const int v = (edge_on ? 1 : 0) | (fog_on ? 2 : 0);
  if (v) {
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, dep3d);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, id3d);
  }
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, layer3d);

  auto bind_comp = [&](CompositeProgram& cp) {
    glUseProgram(cp.prog);
    if (cp.last_mode != static_cast<int>(output)) {
      glUniform1i(cp.mode, static_cast<int>(output));
      cp.last_mode = static_cast<int>(output);
    }
  };

  if (!full_pass) {
    glDisable(GL_DEPTH_TEST);
    bind_comp(fast_nd[v]);
    if (!skip) glDrawArrays(GL_TRIANGLES, 0, 3);
  } else {
    glClearDepthf(1.f);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_ALWAYS); glDepthMask(GL_TRUE);
    bind_comp(fast[v]);
    if (!skip) glDrawArrays(GL_TRIANGLES, 0, 3);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_FALSE);
    bind_comp(full[v]);
    if (!skip) glDrawArrays(GL_TRIANGLES, 0, 3);
    const GLenum dead = GL_DEPTH_ATTACHMENT;
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &dead);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
  }
  glBindVertexArray(0);
}

} // namespace ds::sdl

#endif // DSPERATE_GLES
