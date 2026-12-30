// Native renderer: blits, presentation and FPS counter

#include "gpu/native/renderer_internal.h"
#include "game/frame_rate.h"
#include "input/touch_controls.h"
#include "menu/video_settings.h"

SST_CVAR(double, touch_tablet_scale, 0.8, "Touch controls on a screen taller than 16:9 (a 16:10 tablet): the pad's buttons and stick this size (1 = as on phones; 0.5-1)");

namespace sst::native
{
  using namespace renderer_detail;

  // Blit bindings: b0 = 8 constants (offset, flags, gamma, FXAA rectangle), t0 = source, s0 = linear clamp
  bool Renderer::CreateBlitResources()
  {
    // Shaders in renderer_shaders; bindings in blit_prelude.hlsli. MSAA uses BLIT_MS, text draws FPS, B-spline upscales bloom.
    blit_ready_ = CompileRendererShader("blit_vs", blit_vs_) && CompileRendererShader("blit_ps", blit_ps_) && CompileRendererShader("blit_text_ps", blit_ps_text_) &&
                  CompileRendererShader("blit_ms_ps", blit_ps_ms_) && CompileRendererShader("blit_fxaa_ps", blit_ps_fxaa_) && CompileRendererShader("blit_bspline_ps", blit_ps_bspline_);

    // Optional scene depth copy for glow occlusion
    if (blit_ready_ && !CompileRendererShader("blit_depth_ps", blit_ps_depth_))
      blit_ps_depth_.clear();

    // Compile touch overlay shader on supported platforms
    if (blit_ready_ && sst::input::touch::Supported() && !CompileRendererShader("touch_ps", blit_ps_touch_))
      blit_ps_touch_.clear();

    return blit_ready_;
  }

  gfx::Pipeline *Renderer::GetBlitPipeline(DXGI_FORMAT format, uint32_t kind)
  {
    const uint32_t pso_key = uint32_t(format) | (kind << 16);
    auto it = blit_pipelines_.find(pso_key);

    if (it != blit_pipelines_.end())
      return it->second.get();

    const std::vector<uint8_t> &ps = kind == 1 ? blit_ps_ms_ : kind == 2 ? blit_ps_fxaa_
                                                           : kind == 3   ? blit_ps_text_
                                                           : kind == 4   ? blit_ps_bspline_
                                                           : kind == 5   ? blit_ps_touch_
                                                                         : blit_ps_;

    if (ps.empty())
      return nullptr;
    gfx::PipelineDesc d;
    d.layout = gfx::Layout::kBlit;
    d.vs = {blit_vs_.data(), blit_vs_.size(), 0};
    d.ps = {ps.data(), ps.size(), 0};
    d.blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    if (kind == 3 || kind == 5)
    {
      D3D12_RENDER_TARGET_BLEND_DESC &b = d.blend.RenderTarget[0];
      b.BlendEnable = TRUE;
      b.SrcBlend = D3D12_BLEND_SRC_ALPHA;
      b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
      b.BlendOp = D3D12_BLEND_OP_ADD;
      b.SrcBlendAlpha = D3D12_BLEND_ONE;
      b.DestBlendAlpha = D3D12_BLEND_ZERO;
      b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      b.LogicOp = D3D12_LOGIC_OP_NOOP;
    }

    d.raster.FillMode = D3D12_FILL_MODE_SOLID;
    d.raster.CullMode = D3D12_CULL_MODE_NONE;
    d.raster.DepthClipEnable = TRUE;
    d.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.rtv = format;
    d.samples = 1;
    gfx::PipelineRef pso = gfx_->CreatePipeline(d);
    return blit_pipelines_.emplace(pso_key, pso).first->second.get();
  }

  void Renderer::Blit(uint32_t src_srv, int32_t src_x, int32_t src_y, uint32_t rtv, DXGI_FORMAT format, const D3D12_RECT &dst, bool swap_rb, float gamma, uint32_t src_samples, bool fxaa)
  {
    // src_samples: bits 0-7 MSAA, 0x100 depth, 0x200 dither (single-sample, no FXAA), bits 10-11 depth reduction shift (farthest of 4 per texel)
    const uint32_t samples = std::max(src_samples & 0xFF, 1u);
    const uint32_t shift = (src_samples >> 10) & 3;
    const uint32_t kind = samples > 1 ? 1 : fxaa ? 2
                                                 : 0;
    gfx::Pipeline *pso = GetBlitPipeline(format, kind);

    if (!pso || dst.right <= dst.left || dst.bottom <= dst.top)
      return;

    list_->SetLayout(gfx::Layout::kBlit);
    list_->SetPipeline(*pso);
    int32_t gamma_bits = 0;

    if (gamma > 0 && gamma != 1.0f)
      std::memcpy(&gamma_bits, &gamma, 4);

    const int32_t flags = (swap_rb ? 1 : 0) | int32_t(samples << 8) | int32_t((src_samples & 0x300) << 8) | int32_t(shift << 20);
    const int32_t offset[8] = {int32_t(src_x - (dst.left << shift)), int32_t(src_y - (dst.top << shift)), flags, gamma_bits, src_x, src_y,
                               int32_t(src_x + ((dst.right - dst.left) << shift)), int32_t(src_y + ((dst.bottom - dst.top) << shift))};
    list_->SetBlitConstants(offset, 8);
    list_->SetBlitSource(src_srv);
    list_->DiscardNext(rtv, dst); // Skip loading the target for full opaque copies
    list_->SetTargets(rtv, gfx::CommandList::kNoView);

    // Fullscreen triangle; viewport and scissor define destination
    const D3D12_VIEWPORT vp = {float(dst.left), float(dst.top), float(dst.right - dst.left), float(dst.bottom - dst.top), 0, 1};
    list_->SetViewport(vp);
    list_->SetScissor(dst);
    list_->SetTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    NoteDraw(0, 1);
    list_->Draw(3, 0);
    RestoreDrawState();
  }

  // Copy resolved scene depth (R32) to occlude glow markers and trails
  void Renderer::FillGlowDepth(HostRT &d, const ResolvedTexture &src)
  {
    if (blit_ps_depth_.empty())
      return;

    if (!glow_depth_pso_)
    {
      gfx::PipelineDesc pd;
      pd.layout = gfx::Layout::kBlit;
      pd.vs = {blit_vs_.data(), blit_vs_.size(), 0};
      pd.ps = {blit_ps_depth_.data(), blit_ps_depth_.size(), 0};
      pd.depth.DepthEnable = TRUE;
      pd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      pd.depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
      pd.raster.FillMode = D3D12_FILL_MODE_SOLID;
      pd.raster.CullMode = D3D12_CULL_MODE_NONE;
      pd.raster.DepthClipEnable = TRUE;
      pd.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      pd.dsv = d.format;
      pd.samples = d.samples;
      glow_depth_pso_ = gfx_->CreatePipeline(pd);

      if (!glow_depth_pso_)
      {
        blit_ps_depth_.clear();
        REXLOG_WARN("[sst-native] glow occlusion: the depth copy pipeline couldn't be made; glow stays unoccluded");
        return;
      }
    }

    const D3D12_RECT dst = Scaled({0, 0, LONG(d.width), LONG(d.height)}, d.scale);
    const D3D12_RECT sr = Scaled({0, 0, LONG(src.width), LONG(src.height)}, src.scale);

    if (dst.right <= 0 || dst.bottom <= 0 || sr.right <= 0 || sr.bottom <= 0)
      return;

    SetRTState(d, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    d.uniform = false;
    list_->SetLayout(gfx::Layout::kBlit);
    list_->SetPipeline(*glow_depth_pso_);
    const int32_t c[8] = {int32_t(sr.right), int32_t(sr.bottom), int32_t(dst.right), int32_t(dst.bottom), 0, 0, 0, 0};
    list_->SetBlitConstants(c, 8);
    list_->SetBlitSource(src.srv);
    list_->SetTargets(gfx::CommandList::kNoView, RtDsv(d.view));
    const D3D12_VIEWPORT vp = {0, 0, float(dst.right), float(dst.bottom), 0, 1};
    list_->SetViewport(vp);
    list_->SetScissor(dst);
    list_->SetTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    NoteDraw(0, 1);
    list_->Draw(3, 0);
    RestoreDrawState();
    d.glow_filled = submitted_;
    ++stats_.glow_depth_fills;
  }

  // Cubic B-spline scaled copy; rectangles use host pixels
  void Renderer::BlitSmooth(uint32_t src_srv, const D3D12_RECT &src_rect, uint32_t rtv, DXGI_FORMAT format, const D3D12_RECT &dst, bool swap_rb)
  {
    gfx::Pipeline *pso = GetBlitPipeline(format, 4);

    if (!pso || dst.right <= dst.left || dst.bottom <= dst.top)
      return;

    list_->SetLayout(gfx::Layout::kBlit);
    list_->SetPipeline(*pso);
    const int32_t size = int32_t(uint32_t(dst.right - dst.left) | (uint32_t(dst.bottom - dst.top) << 16));
    const int32_t c[8] = {int32_t(dst.left), int32_t(dst.top), swap_rb ? 1 : 0, size, int32_t(src_rect.left), int32_t(src_rect.top), int32_t(src_rect.right), int32_t(src_rect.bottom)};
    list_->SetBlitConstants(c, 8);
    list_->SetBlitSource(src_srv);
    list_->DiscardNext(rtv, dst);
    list_->SetTargets(rtv, gfx::CommandList::kNoView);
    const D3D12_VIEWPORT vp = {float(dst.left), float(dst.top), float(dst.right - dst.left), float(dst.bottom - dst.top), 0, 1};
    list_->SetViewport(vp);
    list_->SetScissor(dst);
    list_->SetTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    NoteDraw(0, 1);
    list_->Draw(3, 0);
    RestoreDrawState();
  }

  void Renderer::RestoreDrawState()
  {
    list_->SetLayout(gfx::Layout::kDraw);
    bound_targets_ = 0;
  }

  // Present the last full-size resolve, or the last color target
  void Renderer::PresentRenderTargets()
  {
    const D3D12_RECT full = Scaled({0, 0, LONG(width_), LONG(height_)}, output_scale_[target_]);

    // Finish the scene copy before presenting its page
    if (scene_direct_.valid && present_page_ && present_page_ == scene_direct_.page)
      EndSceneDirect("the present showing its page", SceneEnd::kCopy);

    // Look up by page in case the resolved texture changed
    ResolvedTexture *present_source_ = nullptr;

    if (present_page_)
    {
      auto it = resolved_.find(present_page_);

      if (it != resolved_.end())
        present_source_ = it->second.get();
    }

    // Present directly from the target if the front-buffer copy was deferred
    bool shown_direct = false;

    // Restore the source target after overlays to avoid ending the present pass
    HostRT *restore_rt = nullptr;
    bool restore_flush = false;

    if (deferred_front_.valid && deferred_front_.page == present_page_ && present_source_)
    {
      auto sit = color_rts_.find(deferred_front_.surface);

      if (sit != color_rts_.end() && sit->second.srv)
      {
        HostRT &rt = sit->second;
        deferred_front_.valid = false;
        front_skipped_.insert(present_page_);
        ++stats_.front_copies_skipped;
        ++stats_.presented_from_resolve;

        if (!SwapPresent(rt))
        {
          SetRTState(rt, kShaderRead, false);
          Blit(rt.srv, 0, 0, OutRtv(), DXGI_FORMAT(output_format_[target_]), full, false, gamma_, sst::cvars::present_dither.Get() ? 0x201u : 1u);
          restore_rt = &rt; // Restore after overlays
        }

        shown_direct = true;

        static bool s_logged = false;

        if (!s_logged)
        {
          s_logged = true;
          REXLOG_INFO("[sst-native] present: the frame's target {:08X} shown directly, its front-buffer copy into {:08X} not made (sst_native_present_from_target); red / blue kept in order", sit->first, present_page_ << 12);
        }
      }
    }

    FlushDeferredFrontResolve("the present showing another page");

    if (present_page_)
      front_pages_.insert(present_page_);

    present_page_ = 0;

    if (shown_direct)
    {
    }
    else if (present_source_ && present_source_->srv && !present_source_->volume)
    {
      ++stats_.presented_from_resolve;

      if (present_source_->state != kShaderRead)
      {
        list_->Barrier(*present_source_->resource, present_source_->state, kShaderRead);
        present_source_->state = kShaderRead;
      }

      // Format timings: every 32 frames for ~4 min. A: 16-bit to 8-bit; B: 8-bit to output.
      if (pass_sample_frame_ && submitted_ < 60 * 240 && sst::cvars::native_present_timing.Get())
      {
        ResolvedTexture *t8 = GetResolvedTexture(0xFFFFF000u, 6, width_, height_, 1, false, output_scale_[target_], false);

        if (t8 && t8->srv && !t8->rtvs.empty())
        {
          if (t8->state != D3D12_RESOURCE_STATE_RENDER_TARGET)
          {
            list_->Barrier(*t8->resource, t8->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            t8->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
          }

          list_->PassLabel(12, "timing A: 16-bit frame -> 8-bit copy");
          Blit(present_source_->srv, 0, 0, t8->rtvs[0], t8->format, full, false, 0.0f, 1u);

          // C: 16-bit to 8-bit with gamma and dither
          list_->SplitPass();
          list_->PassLabel(11, "timing C: 16-bit frame -> 8-bit copy, gamma + dither");
          Blit(present_source_->srv, 0, 0, t8->rtvs[0], t8->format, full, present_source_->rb_swapped, gamma_, sst::cvars::present_dither.Get() ? 0x201u : 1u);
          // D: real frame pixels to a non-output 10-bit texture (avoid uniform compression)
          if (ResolvedTexture *t10 = GetResolvedTexture(0xFFFFE000u, 7, width_, height_, 1, false, output_scale_[target_], false); t10 && !t10->rtvs.empty())
          {
            if (t10->state != D3D12_RESOURCE_STATE_RENDER_TARGET)
            {
              list_->Barrier(*t10->resource, t10->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
              t10->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }

            list_->SplitPass();
            list_->PassLabel(10, "timing D: 16-bit frame -> 10-bit texture (not an output)");
            Blit(present_source_->srv, 0, 0, t10->rtvs[0], t10->format, full, false, 0.0f, 1u);
          }

          list_->Barrier(*t8->resource, D3D12_RESOURCE_STATE_RENDER_TARGET, kShaderRead);
          t8->state = kShaderRead;

          // E: same as B without dither
          list_->SplitPass();
          list_->PassLabel(9, "timing E: 8-bit copy -> output, no dither");
          Blit(t8->srv, 0, 0, OutRtv(), DXGI_FORMAT(output_format_[target_]), full, present_source_->rb_swapped, gamma_, 1u);
          list_->SplitPass();
          list_->PassLabel(13, "timing B: 8-bit copy -> output");
          Blit(t8->srv, 0, 0, OutRtv(), DXGI_FORMAT(output_format_[target_]), full, present_source_->rb_swapped, gamma_, sst::cvars::present_dither.Get() ? 0x201u : 1u);
          list_->SplitPass();
          list_->PassLabel(4, "present");
        }
      }

      Blit(present_source_->srv, 0, 0, OutRtv(), DXGI_FORMAT(output_format_[target_]), full, present_source_->rb_swapped, gamma_, sst::cvars::present_dither.Get() ? 0x201u : 1u);
    }
    else if (last_color_rt_ && last_color_rt_->srv)
    {
      SetRTState(*last_color_rt_, kShaderRead);
      Blit(last_color_rt_->srv, 0, 0, OutRtv(), DXGI_FORMAT(output_format_[target_]), full, false, gamma_, last_color_rt_->samples);
      restore_rt = last_color_rt_;
      restore_flush = true;
    }

    last_color_rt_ = nullptr;

    // Draw overlays in the present pass; include them in its timing
    if (sst::cvars::fps_counter.Get())
      DrawFpsCounter(full);

    DrawTouchOverlay(full);

    if (restore_rt)
      SetRTState(*restore_rt, D3D12_RESOURCE_STATE_RENDER_TARGET, restore_flush);
  }

  void Renderer::DrawTouchOverlay(const D3D12_RECT &output)
  {
    namespace touch = sst::input::touch;
    const LONG w = output.right - output.left, h = output.bottom - output.top;

    if (w <= 0 || h <= 0 || blit_ps_touch_.empty())
      return;

    touch::SetFrameAspect(float(w) / float(h));

    // Fit the touch overlay within the 16:9 UI area on taller screens, preserving item proportions and touch alignment. Scale down tablet controls using touch_tablet_scale.
    const float squash = std::clamp(DisplayStretch(), 0.75f, 1.0f);
    const uint32_t squash_bits = uint32_t(std::lround((1.0f - squash) * 1000.0f)) << 24;
    const float tablet = squash < 0.99f ? float(std::clamp(sst::cvars::touch_tablet_scale.Get(), 0.5, 1.0)) : 1.0f;
    touch::DrawItem items[320];
    const size_t n = touch::GetDrawItems(items, std::size(items));

    if (!n)
      return;

    gfx::Pipeline *pso = GetBlitPipeline(DXGI_FORMAT(output_format_[target_]), 5);

    if (!pso)
      return;

    // Text (shape 24) uses the cached game font or fallback block font
    uint32_t font_srv = TextureCache::kNone;
    uint32_t font_fetch[6];

    if (textures_ && std::any_of(items, items + n, [](const touch::DrawItem &it)
                                 { return it.shape == 24; }) &&
        touch::OverlayFontFetch(font_fetch))
    {
      const TextureCache::AllocateFn allocate = [this](size_t size)
      {
        const Upload u = Allocate(size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        return TextureCache::UploadSpace{u.cpu, u.buffer, u.offset};
      };
      font_srv = textures_->GetTexture(TextureUploadList(), allocate, font_fetch, 1);

      if (font_srv == TextureCache::kDeferred)
        font_srv = TextureCache::kNone;

      static bool s_logged = false;

      if (!s_logged)
      {
        s_logged = true;
        REXLOG_INFO("[sst-touch] overlay font page {:08X} ({}x{}, format {}): {}", font_fetch[1] & ~0xFFFu, (font_fetch[2] & 0x1FFF) + 1,
                    ((font_fetch[2] >> 13) & 0x1FFF) + 1, font_fetch[1] & 0x3F, font_srv == TextureCache::kNone ? "not uploadable, block font" : "bound");
      }
    }

    list_->SetLayout(gfx::Layout::kBlit);
    list_->SetPipeline(*pso);
    list_->SetTargets(OutRtv(), gfx::CommandList::kNoView);
    list_->SetTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    if (font_srv != TextureCache::kNone)
      list_->SetBlitSource(font_srv);

    for (size_t i = 0; i < n; ++i)
    {
      touch::DrawItem it = items[i];

      if (it.shape == 24 && font_srv == TextureCache::kNone)
        it.shape = it.fallback, it.width = 0; // Center the square fallback glyph

      const float scale = it.shape == 14 ? 1.45f : 1.0f; // Leave room for the stick knob
      const bool round = it.width <= 0 && it.shape < 21; // (the pad's controls: buttons, stick, d-pad, camera, pause)
      const float k = round ? tablet : 1.0f;
      const int32_t size = std::max<int32_t>(4, int32_t(it.radius * k * scale * 2.0f * float(h))); // (width in frame pixels; it.radius is in box heights)
      const int32_t size_y = std::max<int32_t>(4, int32_t(float(size) * squash));
      const int32_t cx = int32_t(float(output.left) + it.x * float(w)), cy = int32_t(float(output.top) + (0.5f + (it.y - 0.5f) * squash) * float(h));
      D3D12_RECT box = {cx - size / 2, cy - size_y / 2, cx - size / 2 + size, cy - size_y / 2 + size_y};

      if (it.shape == 21)
        box = output; // Dim the full frame in the layout editor
      else if (it.width > 0)
      {
        // Panel/button half-extents in frame-height units
        const int32_t hw = int32_t(it.width * float(h)), hh = int32_t(it.radius * float(h) * squash);
        box = {cx - hw, cy - hh, cx + hw, cy + hh};
      }
      const D3D12_RECT clipped = {std::max(box.left, output.left), std::max(box.top, output.top), std::min(box.right, output.right), std::min(box.bottom, output.bottom)};

      if (clipped.right <= clipped.left || clipped.bottom <= clipped.top)
        continue;

      const uint32_t flags = (it.shape == 21 ? 0u : squash_bits) | it.shape | (it.pressed ? 0x100u : 0u) | (it.no_label ? 0x200u : 0u) | (it.panel ? 0x400u : 0u) | (uint32_t(it.style & 3) << 11) | (it.disabled ? 0x2000u : 0u) | (uint32_t(it.fade) << 16);
      int32_t c[8] = {int32_t(box.left), int32_t(box.top), size, int32_t(flags), int32_t(it.knob_x * k * float(h)), int32_t(it.knob_y * k * float(h)), int32_t(box.right - box.left), int32_t(box.bottom - box.top)};

      if (it.shape == 24) // Glyph rectangle: x0 | y0 << 16, x1 | y1 << 16
        c[4] = int32_t(uint32_t(it.glyph[0]) | uint32_t(it.glyph[1]) << 16), c[5] = int32_t(uint32_t(it.glyph[2]) | uint32_t(it.glyph[3]) << 16);

      list_->SetBlitConstants(c, 8);
      const D3D12_VIEWPORT vp = {float(box.left), float(box.top), float(box.right - box.left), float(box.bottom - box.top), 0, 1};
      list_->SetViewport(vp);
      list_->SetScissor(clipped);
      NoteDraw(0, 1);
      list_->Draw(3, 0);
    }

    RestoreDrawState();
  }

  void Renderer::DrawFpsCounter(const D3D12_RECT &output)
  {
    // Presented FPS, updated twice per second
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t frames = shown_frames_.load(std::memory_order_relaxed);
    constexpr double kFreq = 1e9;

    if (!fps_last_tick_)
    {
      fps_last_tick_ = now;
      fps_last_frames_ = frames;
    }
    else if (double(now - fps_last_tick_) >= kFreq * 0.5)
    {
      const double fps = double(frames - fps_last_frames_) * kFreq / double(now - fps_last_tick_);
      fps_tenths_ = uint32_t(std::clamp(fps * 10.0 + 0.5, 0.0, 9999.0));
      fps_last_tick_ = now;
      fps_last_frames_ = frames;
    }

    gfx::Pipeline *pso = GetBlitPipeline(DXGI_FORMAT(output_format_[target_]), 3);

    if (!pso)
      return;

    const LONG out_h = output.bottom - output.top;
    const int32_t px = std::max<int32_t>(2, int32_t(out_h / 240));
    const int32_t chars = fps_tenths_ >= 1000 ? 5 : fps_tenths_ >= 100 ? 4
                                                                       : 3;
    // Phone inset for rounded corners and camera housing
    const int32_t left = sst::menu::video::kPhone ? int32_t(out_h * 0.09f) : px * 4;
    const int32_t top = sst::menu::video::kPhone ? int32_t(out_h * 0.035f) : px * 4;
    const D3D12_RECT box = {left, top, left + px * (chars * 4 + 1), top + px * 7};
    list_->SetLayout(gfx::Layout::kBlit);
    list_->SetPipeline(*pso);
    const int32_t c[4] = {int32_t(box.left), int32_t(box.top), px, int32_t(fps_tenths_)};
    list_->SetBlitConstants(c, 4);
    list_->SetTargets(OutRtv(), gfx::CommandList::kNoView);
    const D3D12_VIEWPORT vp = {float(box.left), float(box.top), float(box.right - box.left), float(box.bottom - box.top), 0, 1};
    list_->SetViewport(vp);
    list_->SetScissor(box);
    list_->SetTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    NoteDraw(0, 1);
    list_->Draw(3, 0);
    RestoreDrawState();
  }

  // Aspect: 0 4:3, 1 16:9, 2 16:10, 3 21:9, 4 32:9. 4:3 uses startup 1280x1024 mode; restart required.
  int Renderer::DisplayAspect() const
  {
    int aspect = std::clamp(sst::cvars::aspect.Get(), 0, 4);

    if (height_ > 720)
      aspect = 0;
    else if (aspect == 0)
      aspect = 1;

    return aspect;
  }

  // Display width relative to game aspect (1 in 4:3 mode)
  float Renderer::DisplayStretch() const
  {
    return height_ > 720 ? 1.0f : sst::menu::video::AspectValue(DisplayAspect()) / (16.0f / 9.0f);
  }

  gfx::Texture *Renderer::Acquire(uint32_t *slot, uint32_t *width, uint32_t *height)
  {
    std::unique_lock lock(slot_mutex_);

    if (latest_ < 0)
      return nullptr;

    // Threaded: present in order, wait briefly for late frames, catch up if >2 queued.
    const bool queued = threaded_ && sst::cvars::native_present_queue.Get();
    uint64_t want = latest_seq_;

    if (queued && acquired_seq_)
    {
      want = acquired_seq_ + 1;

      if (latest_seq_ < want)
      {
        // At 30 a repeat holds the picture for 67 ms: wait longer for the late frame (within one 60 Hz refresh)
        const bool game30 = sst::frame_rate::SwapInterval() >= 2;
        const int set_ms = sst::cvars::native_present_wait_ms.Get();
        const int wait_ms = game30 && set_ms > 0 ? std::max(set_ms, 12) : set_ms;

        if (wait_ms > 0)
        {
          frame_cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&]
                             { return latest_seq_ >= want; });
        }
      }

      if (latest_seq_ > acquired_seq_ + 2)
        want = latest_seq_ - 1;
    }

    int pick = -1;

    if (latest_seq_ >= want)
    {
      for (uint32_t i = 0; i < kOutputs; ++i)
      {
        if (output_seq_[i] >= want && output_seq_[i] <= latest_seq_ && (pick < 0 || output_seq_[i] < output_seq_[pick]))
          pick = int(i);
      }
    }

    ++acquires_;

    if (pick < 0)
    {
      // Repeat the last frame if nothing new
      ++acquire_repeats_;
      pick = acquired_slot_ >= 0 ? acquired_slot_ : latest_;
    }
    else
    {
      if (acquired_seq_ && output_seq_[pick] > acquired_seq_ + 1)
        acquire_skips_ += output_seq_[pick] - acquired_seq_ - 1;

      acquired_seq_ = output_seq_[pick];

      if (acquired_slot_ != pick)
        prev_acquired_slot_ = acquired_slot_;

      acquired_slot_ = pick;
      shown_frames_.fetch_add(1, std::memory_order_relaxed);
    }

    pinned_ = pick;
    *slot = uint32_t(pick);
    *width = PxU(width_, output_scale_[pick].x);
    *height = PxU(height_, output_scale_[pick].y);
    return outputs_[pick].get();
  }

  void Renderer::Release(uint32_t slot)
  {
    std::lock_guard lock(slot_mutex_);

    if (pinned_ == int(slot))
      pinned_ = -1;
  }
}