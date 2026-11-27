// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "frontend/sdl/gl_frame_presenter.h"
#include "core/gpu/kernels.h"
#include "core/nds.h"
#include "frontend/sdl/debug_options.h"
#include "frontend/sdl/display.h"
#include "frontend/sdl/present_thread.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#if DSPERATE_NEON
#include <arm_neon.h>
#endif

namespace ds::sdl {

GlFramePresenter::~GlFramePresenter() {
  if (job_) PresentThread::get().wait(job_);
}

bool GlFramePresenter::open_hires(NDS& nds, Display& top, u32 scale, bool fallback) {
  if (!top.gl()) { std::fprintf(stderr, "hires3d: needs video.sink = renderer and GLES; showing 1x\n"); return false; }
  auto gl = std::make_unique<GlHires>();
  std::string why;
  bool ok = false;
  PresentThread& pt = PresentThread::get();
  pt.wait(pt.post([&] { top.gl()->make_current(); ok = gl->init(scale, &why); }));
  if (!ok) { std::fprintf(stderr, "hires3d: unavailable (%s)\n", why.c_str()); return false; }
  nds.gpu3d.renderer().set_display_list(true);
  nds.gpu.set_hires(true);
  gl_ = std::move(gl);
  governor_.set_fallback(fallback);
  if (debug::options().hires_half) governor_.pin_half();
  std::fprintf(stderr, "hires3d: %ux on the GPU (%ux%u)\n", scale, 256 * scale, 192 * scale);
  return true;
}

void GlFramePresenter::close_hires(NDS& nds, Display& top) {
  PresentThread& pt = PresentThread::get();
  pt.wait(job_);
  if (gl_) {   // its GL objects deleted in their own context group, on the thread that owns it
    std::unique_ptr<GlHires> gl = std::move(gl_);
    pt.wait(pt.post([&] { if (top.gl()) top.gl()->make_current(); gl.reset(); }));
  }
  for (Capture& c : caps_) { c.tex = 0; c.img.clear(); }   // their textures were GlHires's
  cap_next_ = 0;
  snap_ = Snapshot{};
  governor_ = HiresGovernor{};
  fit_ = -1;
  period_left_ = 0;
  skipping_ = hi_now_ = false;
  nds.gpu3d.renderer().set_display_list(false);
  nds.gpu.set_hires(false);
}

void GlFramePresenter::say_mode() const {
  if (!verbose_) return;
  switch (governor_.mode()) {
  case HiresGovernor::Mode::Half:
    std::fprintf(stderr, "hires3d: GPU behind, every other frame shown (%u times so far; every frame probed after %u frames)\n",
                 governor_.halves(), governor_.wait_frames());
    break;
  case HiresGovernor::Mode::Full: std::fprintf(stderr, "hires3d: every frame shown again\n"); break;
  case HiresGovernor::Mode::Low: std::fprintf(stderr, "hires3d: GPU behind, 3D at 1x until the next launch\n"); break;
  }
}

void GlFramePresenter::present(NDS& nds, const u32* const fb[2], Display& top, Display* second, const Hooks& hooks) {
  PresentThread& pt = PresentThread::get();
  const bool wait = debug::options().present_wait;
  if (gl_ && debug::options().hires_stats && nds.frame_count % 300 == 0)
    std::fprintf(stderr, "hires3d governor: %s%s; left out %u/120, shown late %u/120, %u probes failed, the next after %u frames\n",
                 governor_.mode() == HiresGovernor::Mode::Full ? "every frame" : governor_.mode() == HiresGovernor::Mode::Half ? "half rate" : "1x",
                 governor_.probing() ? " (probing)" : "", governor_.window_late(), governor_.window_miss(), governor_.probes_failed(),
                 governor_.wait_frames());
  if (gl_ && !fast_ && governor_.mode() == HiresGovernor::Mode::Half) {
    // Even frames shown, odd ones between; the period's rule doesn't apply
    // (a capture between is drawn all the same) and starts afresh after.
    const bool shown = (nds.frame_count & 1) == 0;
    const bool busy = !wait && !pt.done(job_);
    const bool probing = governor_.probing();
    period_left_ = 0;
    hi_now_ = true;
    // The last check of a job's fence, posted a frame ago: while probing,
    // that frame's work was done a frame after it was handed over (at every
    // frame one frame's CPU work overlaps the GPU work before it); otherwise,
    // at a shown frame, that the shown frame before's work is done by now.
    // Left out, or no fence: not in time.
    const int fit = fit_.exchange(-1);
    const bool late = probing ? busy || fit != 1 : shown && (busy || fit == 0);
    if (governor_.frame(late, shown)) say_mode();
    if (governor_.mode() != HiresGovernor::Mode::Half) hi_now_ = governor_.hires();   // changed: shown as it now is
    else {
      const bool check_within = governor_.probing();   // a probe begun this frame counts it
      if (!busy && (check_within || shown)) job_ = pt.post([this, check_within] { fit_ = gl_->frame_end_passed(true, check_within ? kFrameNs : 0); });
      if (!shown) {
        ++between_;
        if (busy) return;
        // A probe draws the frame between too, unshown (Full's load); else
        // only a capture, for the next shown frame.
        const bool probe = governor_.probing();
        if (!probe && gpu::Gpu::hires_capture(nds.gpu.captured_last()) != 1) return;
        pt.wait(job_);
        snapshot(nds, fb);
        if (!probe && !snap_.has_list) return;
        Display* const wins[2] = {&top, second};
        job_ = pt.post([this, wins, probe] { draw(wins, false, probe, probe); });
        return;
      }
      if (busy) { ++late_; return; }
    }
  } else {
    if (period_left_ <= 0) {   // the resolution too changes only between display periods
      hi_now_ = gl_ && governor_.hires();
      skipping_ = !wait && hi_now_ && !pt.done(job_);
      period_left_ = std::max<int>(1, nds.gpu.display_phase_period());
    }
    --period_left_;
    if (gl_ && !fast_ && governor_.frame(skipping_)) say_mode();
    if (skipping_) { ++late_; return; }
  }
  pt.wait(job_);
  if (hooks.handed_over) hooks.handed_over();
  snapshot(nds, fb);
  Display* const wins[2] = {&top, second};
  const bool mark = gl_ && governor_.mode() == HiresGovernor::Mode::Half;
  job_ = pt.post([this, wins, mark, swapped = hooks.swapped] { draw(wins, true, mark); if (swapped) swapped(); });
}

// What the job reads, copied while the emulation waits: the screens, and
// with hi-res 3D the frame's polygon list, the texture arena's new part and
// which of Gpu's two line sets is the frame's.
void GlFramePresenter::snapshot(NDS& nds, const u32* const fb[2]) {
  Snapshot& s = snap_;
  s.screen = -1; s.mode = 0; s.capture = 0; s.has_list = false;
  const int scr = nds.gpu.screen_a();
  const gpu::Renderer3D::FrameRef& ref = nds.gpu.frame_3d_shown();
  if (hi_now_ && scr >= 0 && ref.dlist && nds.gpu.hires_lines()) {
    s.screen = scr;
    s.mode = nds.gpu.display_mode_a();
    s.capture = gpu::Gpu::hires_capture(nds.gpu.captured_last());
    if (s.mode == 1 || s.capture == 1) {
      const gpu::Renderer3D::DisplayList& src = *ref.dlist;
      s.dl.polys.assign(src.polys.begin(), src.polys.begin() + src.npoly);
      s.dl.verts.assign(src.verts.begin(), src.verts.begin() + src.nvert);
      s.dl.post = src.post; s.dl.frame = src.frame; s.dl.npoly = src.npoly; s.dl.nvert = src.nvert; s.dl.epoch = src.epoch; s.dl.valid = src.valid;
      u32 top = 0;
      u64 epoch = 0;
      const std::vector<u32>& arena = nds.gpu3d.renderer().display_arena(&top, &epoch);
      if (epoch != s.arena_epoch) { s.arena_epoch = epoch; s.arena_top = 0; }
      if (s.arena.size() < arena.size()) s.arena.resize(arena.size());
      if (top > s.arena_top) std::memcpy(s.arena.data() + s.arena_top, arena.data() + s.arena_top, (top - s.arena_top) * sizeof(u32));
      s.arena_top = top;
      s.lines = nds.gpu.hires_lines();
      s.has_list = true;
    }
  }
  for (int sc = 0; sc < 2; ++sc) s.fb[sc].assign(fb[sc], fb[sc] + 256 * 192);
}

// On the present thread. A display capture of engine A is drawn at hi-res
// too, and its 1x picture kept (as the DS shows a capture again: 15-bit,
// through VRAM). A screen whose 1x picture is exactly a recent capture's --
// engine A's mode 2, or engine B showing the bank -- shows that capture's
// hi-res picture, whatever order the game moves them in (Golden Sun swaps
// engine A between the screens every frame).
void GlFramePresenter::draw(Display* const wins[2], bool show, bool mark, bool probe) {
  const Snapshot& s = snap_;
  const u32* const sfb[2] = {s.fb[0].data(), s.fb[1].data()};
  auto window_of = [&](int screen) -> Display* {
    for (int i = 0; i < 2; ++i) if (wins[i] && wins[i]->gl() && wins[i]->shows(screen)) return wins[i];
    return nullptr;
  };
  if (gl_ && wins[0]->gl() && s.screen >= 0) {
    wins[0]->gl()->make_current();   // one context group: textures are shared
    auto same5 = [](const u32* a, const u32* b) {   // 5 bits a channel: VRAM's precision
      // Probe four scattered pixels first to reject non-matching captures in O(1).
      if (((a[0] ^ b[0]) | (a[16384] ^ b[16384]) | (a[24704] ^ b[24704]) | (a[49151] ^ b[49151])) & 0xF8F8F8u) return false;
#if DSPERATE_NEON
      const uint32x4_t mask = vdupq_n_u32(0xF8F8F8u);
      for (u32 k = 0; k < 256 * 192; k += 16) {
        const uint32x4_t d0 = veorq_u32(vld1q_u32(a + k), vld1q_u32(b + k));
        const uint32x4_t d1 = veorq_u32(vld1q_u32(a + k + 4), vld1q_u32(b + k + 4));
        const uint32x4_t d2 = veorq_u32(vld1q_u32(a + k + 8), vld1q_u32(b + k + 8));
        const uint32x4_t d3 = veorq_u32(vld1q_u32(a + k + 12), vld1q_u32(b + k + 12));
        const uint32x4_t acc = vandq_u32(vorrq_u32(vorrq_u32(d0, d1), vorrq_u32(d2, d3)), mask);
        const uint64x2_t p64 = vreinterpretq_u64_u32(acc);
        if ((vgetq_lane_u64(p64, 0) | vgetq_lane_u64(p64, 1)) != 0) return false;
      }
#else
      for (u32 k = 0; k < 256 * 192; ++k) if ((a[k] ^ b[k]) & 0xF8F8F8u) return false;
#endif
      return true;
    };
    int shown_from[2] = {-1, -1};
    for (int sc = 0; sc < 2 && show; ++sc)
      for (int k = 0; k < 3; ++k) if (caps_[k].tex && same5(sfb[sc], caps_[k].img.data())) { shown_from[sc] = k; break; }
    if (show)
      for (int sc = 0; sc < 2; ++sc)
        if (shown_from[sc] >= 0) if (Display* w = window_of(sc)) w->gl()->set_hires(sc, caps_[shown_from[sc]].tex);
    const bool now = (show || probe) && s.mode == 1 && s.has_list && shown_from[s.screen] < 0;
    const bool cap = s.capture == 1 && s.has_list;
    if ((now || cap) && s.lines) {
      if (debug::options().hires_bench_at) {
        if (now)
          if (const unsigned tex = gl_->render(s.dl, s.arena, s.arena_top, s.arena_epoch, s.lines))
            if (Display* w = window_of(s.screen)) w->gl()->set_hires(s.screen, tex);
        if (cap) {
          Capture& c = caps_[cap_next_];
          cap_next_ = (cap_next_ + 1) % 3;
          c.img.resize(256 * 192);
          u16 v15[256];
          for (u32 y = 0; y < 192; ++y) {
            gpu::kern::active::capture_a15(s.lines[y].out, 256, v15);
            gpu::kern::active::output_vram_line(v15, 0, &c.img[y * 256]);
          }
          c.tex = gl_->render(s.dl, s.arena, s.arena_top, s.arena_epoch, s.lines, GlHires::kCaptured);
        }
      } else {
        // Stage lines straight from the core's double-buffered array into the GPU
        // SSBO before anything slow (eliminating the 1 MB intermediate copy), and
        // build the capture's 1x reference while s.lines is hot in cache.
        gl_->stage_lines(s.lines);
        Capture* cap_dst = nullptr;
        if (cap) {
          cap_dst = &caps_[cap_next_];
          cap_next_ = (cap_next_ + 1) % 3;
          cap_dst->img.resize(256 * 192);
          u16 v15[256];
          for (u32 y = 0; y < 192; ++y) {
            gpu::kern::active::capture_a15(s.lines[y].out, 256, v15);
            gpu::kern::active::output_vram_line(v15, 0, &cap_dst->img[y * 256]);
          }
        }
        // Draw 3D once even when both shown and captured outputs are needed.
        if (gl_->draw_staged_3d(s.dl, s.arena, s.arena_top, s.arena_epoch)) {
          if (now)
            if (const unsigned tex = gl_->composite_staged(GlHires::kShown))
              if (Display* w = window_of(s.screen)) w->gl()->set_hires(s.screen, tex);
          if (cap_dst) cap_dst->tex = gl_->composite_staged(GlHires::kCaptured);
        } else if (cap_dst) {
          cap_dst->tex = 0;
        }
        gl_->finish_staged();
      }
    }
    if (debug::options().hires_stats) {
      ++n_; n_now_ += now; n_cap_ += s.capture == 1; n_both_ += now && s.capture == 1; n_from_cap_ += (shown_from[0] >= 0) + (shown_from[1] >= 0);
      if (n_ % 300 == 0)
        std::fprintf(stderr, "hires3d: %u frames: %u shown at once, %u captured, %u both, %u screens shown from a capture\n", n_, n_now_, n_cap_, n_both_, n_from_cap_);
    }
  }
  if (show) for (int i = 0; i < 2; ++i) if (wins[i]) wins[i]->draw_gl_now(sfb);
  if (mark) gl_->mark_frame_end();
}

} // namespace ds::sdl
