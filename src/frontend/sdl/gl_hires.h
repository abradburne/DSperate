// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
// Hi-res 3D for the display (video.hires3d). The CPU raster still draws every
// frame at 1x for the emulation (display capture, the 1x picture); the
// frame's polygon list (gpu::Renderer3D::DisplayList) is drawn again here
// through OpenGL ES 3.1 at S x and composited with engine A's 2D planes
// (Engine2D::HiresLine) into an S x picture of that screen, all on the GPU:
// nothing is read back. One render, in two GPU passes:
//
//   draw3d     arena upload   new textures converted to RGB666+A5 once
//              fans           compact 32-byte indexed vertices directly into
//                             a mapped ring buffer, coalesced into state runs
//              raster         single pass with hardware clip-space depth
//                             (linear Z or reversed-Z W-buffer) so Early-Z
//                             and Mali FPK run across opaque, cutout, split,
//                             translucent and stencil-only shadow passes
//   composite  lines upload   only valid/full planes per line into mapped SSBO
//              composite      pass 1: class 0/1 pixels (+ master brightness);
//                             pass 2: colour effects only when a line needs it,
//                             with independent edge-marking and fog builds
//
// The caller has the window's GL context current (the present thread).
#include "core/types.h"
#include "core/gpu/engine2d.h"
#include "core/gpu/render3d.h"

#include <memory>
#include <string>
#include <vector>

namespace ds::sdl {

class GlHires {
public:
  // What render() composites: the screen as shown (master brightness
  // applied), or as a display capture takes it (engine A's graphics, before
  // master brightness).
  enum Output : int { kShown = 0, kCaptured = 1 };
  // Stages a hires-bench run can leave out (debug_options.h), as mask bits.
  enum Stage : u32 { kPrepass = 1, kResolve = 2, kTail = 4, kEdgeFog = 8, kComposite = 16 };

  GlHires();
  ~GlHires();
  // scale 2-4. False (and a reason) when the context cannot do it.
  bool init(u32 scale, std::string* why = nullptr);
  u32 scale() const { return scale_; }
  // Draws the frame's 3D at S x and composites engine A's screen from its
  // kept lines (`lines`, 192 of them). Returns the composited S x texture
  // (RGBA8, row 0 = the DS's top line), or 0 when the frame cannot be drawn
  // at hi-res (show the 1x picture). Results go round a ring of six
  // textures, so the last frames' (shown, and captures shown a frame or two
  // later) stay valid through this one's.
  unsigned render(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch,
                  const gpu::Engine2D::HiresLine* lines, Output output = kShown);

  // Split path for GlFramePresenter: stage `lines` straight from the core's
  // double-buffered HiresLine array (zero intermediate copy), draw 3D once,
  // and composite kShown and/or kCaptured without redoing either.
  void stage_lines(const gpu::Engine2D::HiresLine* lines);
  bool draw_staged_3d(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch);
  unsigned composite_staged(Output output = kShown);
  void finish_staged();

  // Half rate's measure (gl_frame_presenter.h): a fence after a shown frame's
  // work; then whether the GPU is past it (1), not yet (0), or there was none
  // (-1), waiting until `within_ns` after the mark at most (0: not at all).
  // The fence goes once passed, or when `take`.
  void mark_frame_end();
  int frame_end_passed(bool take, s64 within_ns = 0);

  struct Impl;
private:
  bool draw3d(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch);
  unsigned composite(Output output);
  void bench(const gpu::Renderer3D::DisplayList& dl, const std::vector<u32>& arena, u32 arena_top, u64 arena_epoch,
             const gpu::Engine2D::HiresLine* lines, Output output);
  std::unique_ptr<Impl> d_;
  u32 scale_ = 1;
  u32 skip_ = 0;   // Stage bits left out (hires-bench)
};

} // namespace ds::sdl
