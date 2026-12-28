// Native renderer: targets, clears and resolves

#include "gpu/frame_source.h"
#include "gpu/native/renderer_internal.h"

namespace sst::native
{
  using namespace renderer_detail;

  bool Renderer::RenderTargetsEnabled() const
  {
    return sst::cvars::native_render_targets.Get() && blit_ready_;
  }

  uint32_t Renderer::AllocateRtSrv()
  {
    if (rt_srv_next_ < kRtSrvFirst)
      rt_srv_next_ = kRtSrvFirst;

    return rt_srv_next_ < kSrvReserved ? rt_srv_next_++ : 0;
  }

  void Renderer::SetRTState(HostRT &rt, D3D12_RESOURCE_STATES state, bool flush_clears)
  {
    if (rt.swapped_out)
      RefillSwapped(rt);

    if (flush_clears && !rt.pending_clears.empty())
    {
      // Log deferred resolve clears by target and state
      if (LogOnce(0xC1EA000000000000ull ^ (uint64_t(rt.width) << 32) ^ (uint64_t(rt.height) << 16) ^ (uint64_t(state) << 1) ^ uint64_t(rt.depth)))
      {
        const HostRT::RectClear &c = rt.pending_clears.front();
        REXLOG_INFO("[sst-native] resolve clears run: {} clear(s) of a {}x{} {} target (first ({}, {}) - ({}, {})) as it becomes {:X}, after pass kind {}", rt.pending_clears.size(), rt.width, rt.height,
                    rt.depth ? "depth" : "colour", c.rect.left, c.rect.top, c.rect.right, c.rect.bottom, uint32_t(state), uint32_t(pass_pair_));
      }

      FlushRectClears(rt);
    }

    if (rt.state == state)
      return;

    list_->Barrier(*rt.resource, rt.state, state);
    rt.state = state;
  }

  namespace
  {
    bool Overlap(const D3D12_RECT &a, const D3D12_RECT &b)
    {
      return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
    }

    bool Covers(const D3D12_RECT &r, const D3D12_RECT &all)
    {
      return r.left <= all.left && r.top <= all.top && r.right >= all.right && r.bottom >= all.bottom;
    }

    bool SameValue(const float a[4], const float b[4])
    {
      return std::memcmp(a, b, 4 * sizeof(float)) == 0;
    }

    bool ZeroValue(const float v[4])
    {
      return v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == 0.0f;
    }

    // Test whether rectangles cover {0, 0, w, h}
    template <typename V>
    bool CoverAll(const V &v, LONG w, LONG h)
    {
      std::vector<LONG> xs = {0, w}, ys = {0, h};

      for (const auto &c : v)
      {
        xs.push_back(std::clamp(c.rect.left, LONG(0), w));
        xs.push_back(std::clamp(c.rect.right, LONG(0), w));
        ys.push_back(std::clamp(c.rect.top, LONG(0), h));
        ys.push_back(std::clamp(c.rect.bottom, LONG(0), h));
      }

      std::sort(xs.begin(), xs.end());
      xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
      std::sort(ys.begin(), ys.end());
      ys.erase(std::unique(ys.begin(), ys.end()), ys.end());

      for (size_t i = 0; i + 1 < xs.size(); ++i)
      {
        for (size_t j = 0; j + 1 < ys.size(); ++j)
        {
          const D3D12_RECT cell = {xs[i], ys[j], xs[i + 1], ys[j + 1]};
          const bool covered = std::any_of(v.begin(), v.end(), [&](const auto &c)
                                           { return c.rect.left <= cell.left && c.rect.top <= cell.top && c.rect.right >= cell.right && c.rect.bottom >= cell.bottom; });

          if (!covered)
            return false;
        }
      }

      return true;
    }
  }

  void Renderer::NoteUniform(HostRT &rt, const D3D12_RECT &area, const float value[4])
  {
    // Full clears set a uniform value; partial clears preserve it only if equal
    const D3D12_RECT all = Scaled({0, 0, LONG(rt.width), LONG(rt.height)}, rt.scale);

    if (Covers(area, all))
    {
      rt.uniform = true;
      std::memcpy(rt.uniform_value, value, sizeof(rt.uniform_value));
    }
    else if (rt.uniform && !SameValue(rt.uniform_value, value))
      rt.uniform = false;
  }

  void Renderer::DeferRectClear(HostRT &rt, const HostRT::RectClear &c)
  {
    const D3D12_RESOURCE_STATES writable = rt.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;

    // Track uniform values including pending clears (depth: z)
    if (!rt.depth)
      NoteUniform(rt, c.rect, c.color);
    else if (uint32_t(c.flags) & D3D12_CLEAR_FLAG_DEPTH)
    {
      const float v[4] = {c.z, 0, 0, 0};
      NoteUniform(rt, c.rect, v);
    }

    // Defer clears while SceneDirect samples the target
    if (IsSceneDirect(rt))
    {
      if (rt.pending_clears.size() < 16)
      {
        rt.pending_clears.push_back(c);
        ++stats_.rect_clears_deferred;
        return;
      }

      EndSceneDirect("its clears after the copy piling up", SceneEnd::kCopy);
    }

    if (!sst::cvars::native_lazy_resolve_clears.Get() || rt.pending_clears.size() >= 16)
    {
      FlushRectClears(rt);
      SetRTState(rt, writable, false);

      if (rt.depth)
        list_->ClearDsv(RtDsv(rt.view), c.flags, c.z, c.stencil, &c.rect, 1);
      else
        list_->ClearRtv(RtRtv(rt.view), c.color, &c.rect, 1);

      ++stats_.rect_clears_run;
      return;
    }

    rt.pending_clears.push_back(c);
    ++stats_.rect_clears_deferred;

    // Merge equal clears covering the target into a pass-load clear. Treat 720 used rows as full coverage with sst_native_clear_padding_rows.
    const D3D12_RECT host = Scaled({0, 0, LONG(rt.width), LONG(rt.height)}, rt.scale);
    LONG need_bottom = host.bottom;

    if (sst::cvars::native_clear_padding_rows.Get() && rt.height > 720 && rt.height <= 752 && rt.width >= 1280)
      need_bottom = Scaled({0, 0, LONG(rt.width), 720}, rt.scale).bottom;

    const auto same = [&](const HostRT::RectClear &o)
    { return o.flags == c.flags && o.z == c.z && o.stencil == c.stencil && std::memcmp(o.color, c.color, sizeof(c.color)) == 0; };

    if ((rt.pending_clears.size() >= 2 || need_bottom != host.bottom) && std::all_of(rt.pending_clears.begin(), rt.pending_clears.end(), same) && CoverAll(rt.pending_clears, host.right, need_bottom))
    {
      stats_.rect_clears_merged += rt.pending_clears.size();
      rt.pending_clears.clear();
      SetRTState(rt, writable, false);

      if (rt.depth)
        list_->ClearDsv(RtDsv(rt.view), c.flags, c.z, c.stencil, nullptr, 0);
      else
        list_->ClearRtv(RtRtv(rt.view), c.color, nullptr, 0);
    }
  }

  void Renderer::FlushRectClears(HostRT &rt, const D3D12_RECT *read)
  {
    if (rt.pending_clears.empty())
      return;

    // End SceneDirect before flushing its clears
    if (IsSceneDirect(rt))
      EndSceneDirect("its clears run", read ? SceneEnd::kCopy : SceneEnd::kAuto);

    // Flush through the last overlapping clear, preserving order
    size_t n = rt.pending_clears.size();

    if (read)
    {
      n = 0;

      for (size_t i = 0; i < rt.pending_clears.size(); ++i)
      {
        if (Overlap(rt.pending_clears[i].rect, *read))
          n = i + 1;
      }

      if (!n)
        return;
    }

    std::vector<HostRT::RectClear> run(rt.pending_clears.begin(), rt.pending_clears.begin() + n);
    rt.pending_clears.erase(rt.pending_clears.begin(), rt.pending_clears.begin() + n);
    SetRTState(rt, rt.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, false);

    // Extend full 720-row coverage into padding to avoid Metal pass loads
    if (sst::cvars::native_clear_padding_rows.Get() && rt.height > 720 && rt.height <= 752 && rt.width >= 1280)
    {
      const D3D12_RECT host = Scaled({0, 0, LONG(rt.width), LONG(rt.height)}, rt.scale);
      const LONG need_bottom = Scaled({0, 0, LONG(rt.width), 720}, rt.scale).bottom;

      if (CoverAll(run, host.right, need_bottom))
      {
        for (HostRT::RectClear &c : run)
        {
          if (c.rect.bottom >= need_bottom)
            c.rect.bottom = host.bottom;
        }
      }
    }

    for (const HostRT::RectClear &c : run)
    {
      if (rt.depth)
        list_->ClearDsv(RtDsv(rt.view), c.flags, c.z, c.stencil, &c.rect, 1);
      else
        list_->ClearRtv(RtRtv(rt.view), c.color, &c.rect, 1);
    }

    stats_.rect_clears_run += run.size();
  }

  void Renderer::DropRectClears(HostRT &rt, const D3D12_RECT &cleared, D3D12_CLEAR_FLAGS flags)
  {
    // Drop pending clears superseded by a full clear of the same aspects
    if (rt.pending_clears.empty())
      return;

    const D3D12_RECT host = Scaled({0, 0, LONG(rt.width), LONG(rt.height)}, rt.scale);

    if (cleared.left > 0 || cleared.top > 0 || cleared.right < host.right || cleared.bottom < host.bottom)
      return;

    if (rt.depth && std::any_of(rt.pending_clears.begin(), rt.pending_clears.end(), [&](const HostRT::RectClear &c)
                                { return (uint32_t(c.flags) & ~uint32_t(flags)) != 0; }))
      return;

    stats_.rect_clears_dropped += rt.pending_clears.size();
    rt.pending_clears.clear();
  }

  Renderer::HostRT *Renderer::GetHostRT(const uint8_t *base, uint32_t surface, bool depth, Scale2 scale, uint32_t samples, uint32_t min_width, uint32_t min_height)
  {
    if (!PlausibleAddress(surface))
      return nullptr;

    auto &map = depth ? depth_rts_ : color_rts_;

    // Logical size: max of surface size (+0x24) and draw extent
    const uint32_t size = be32(base, surface + 0x24);
    const uint32_t sw = (size >> 18) + 1, sh = ((size >> 3) & 0x7FFF) + 1;

    // Use 720 rows for scene color/depth targets for SceneDirect, regardless of width or viewport height (2x MSAA may report 640 wide).
    const bool scene_720 = sst::cvars::native_scene_direct.Get() && height_ == 720 && sh > 720 && sh <= 752 && scene_surfaces_.count(surface);
    const uint32_t w = std::clamp(std::max(sw, min_width), 1u, 4096u);
    const uint32_t h = scene_720 ? 720u : std::clamp(std::max(sh, min_height), 1u, 4096u);
    const uint32_t guest_format = (be32(base, surface + 0x1C) >> 16) & 0xF;

    // Use 16-bit color for smooth bloom; 8-bit when bloom is off
    const bool frame_16 = !depth && guest_format == 0 && samples == 1 && sw >= width_ && sh >= height_ && sst::cvars::native_frame_16bit.Get() && !bloom_off_ && Frame16Supported();

    // Store full-size RGB10A2 as RGBA16 (sst_native_10bit_as_16): ~4x faster passes on Apple GPUs
    const bool wide_10 = !depth && (guest_format == 2 || guest_format == 10) && samples == 1 && sw >= width_ && sh >= height_ && sst::cvars::native_10bit_as_16.Get() && Frame16Supported();
    const DXGI_FORMAT color_format = frame_16 || wide_10 ? DXGI_FORMAT_R16G16B16A16_UNORM : ColorTargetFormat(guest_format);

    // Log full-size RGB10A2 targets
    if (color_format == DXGI_FORMAT_R10G10B10A2_UNORM && w >= 1000 && LogOnce(0x10B1700000000000ull ^ (uint64_t(surface) << 8) ^ guest_format))
      REXLOG_INFO("[sst-native] render target {:08X}: {}x{} RGB10A2 (guest format {}, surface {}x{}, screen {}x{})", surface, w, h, guest_format, sw, sh, width_, height_);

    samples = UsableSamples(depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : color_format, samples);
    auto it = map.find(surface);

    if (it != map.end())
    {
      HostRT &rt = it->second;

      if (rt.width >= w && rt.height >= h && rt.scale == scale && rt.samples == samples && (depth || (rt.guest_format == guest_format && rt.format == color_format)))
        return &rt;

      // Finish SceneDirect before replacing its target
      if (IsSceneDirect(rt))
        EndSceneDirect("its target remade", SceneEnd::kCopy);

      // Recreate resized or reformatted targets; retain old textures until GPU completion
      if (!depth && rt.guest_format != guest_format && LogOnce(0xA800000000000000ull ^ (uint64_t(surface) << 8) ^ guest_format))
        REXLOG_INFO("[sst-native] render target {:08X} changed format {} -> {}", surface, rt.guest_format, guest_format);

      retired_rts_.push_back({gfx_->LastSubmitted() + 1, rt.resource});
    }

    HostRT rt;
    rt.depth = depth;
    rt.width = std::max(w, it != map.end() ? it->second.width : 0u);
    rt.height = std::max(h, it != map.end() ? it->second.height : 0u);
    rt.guest_format = guest_format;
    rt.scale = scale;
    rt.samples = samples;
    rt.format = depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : color_format;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = PxU(rt.width, scale.x);
    desc.Height = PxU(rt.height, scale.y);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = depth ? DXGI_FORMAT_R32G8X24_TYPELESS : rt.format;
    desc.SampleDesc.Count = samples;
    desc.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = rt.format;
    rt.state = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    rt.resource = gfx_->CreateTexture(desc, rt.state, &clear);

    if (!rt.resource)
    {
      if (LogOnce(0xA900000000000000ull ^ surface))
        REXLOG_WARN("[sst-native] could not create the {}x{} {} target for surface {:08X}", rt.width, rt.height, depth ? "depth" : "colour", surface);

      return nullptr;
    }

    {
      rt.resource->SetName(std::format("sst {} target {:08X} {}x{}", depth ? "depth" : "colour", surface, rt.width, rt.height));
    }

    // Reuse existing view slots
    if (it != map.end())
    {
      rt.view = it->second.view;
      rt.srv = it->second.srv;
    }
    else
    {
      rt.view = depth ? rt_dsv_next_++ : rt_rtv_next_++;
      rt.srv = AllocateRtSrv();

      if ((depth && rt.view >= kRtDsvCount) || (!depth && rt.view >= kRtRtvCount) || !rt.srv)
      {
        if (LogOnce(0xAA00000000000000ull))
          REXLOG_WARN("[sst-native] out of render-target descriptors");

        return nullptr;
      }
    }

    if (depth)
    {
      D3D12_DEPTH_STENCIL_VIEW_DESC dd = {};
      dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
      dd.ViewDimension = samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
      gfx_->WriteDsv(RtDsv(rt.view), *rt.resource, &dd);
    }
    else
    {
      gfx_->WriteRtv(RtRtv(rt.view), *rt.resource, nullptr);
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : rt.format;
    sd.ViewDimension = samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    gfx_->WriteSrv(rt.srv, *rt.resource, sd);

    ++stats_.host_rts;
    REXLOG_INFO("[sst-native] render target {:08X}: {}x{} {}{} (surface {}x{}, guest format {}){}", surface, rt.width, rt.height, depth ? "depth D32S8" : "colour", samples > 1 ? std::format(" {}x MSAA", samples) : std::string(), sw, sh, guest_format, scale != Scale2{} ? std::format(", host {}x{}", PxU(rt.width, scale.x), PxU(rt.height, scale.y)) : std::string());
    bound_targets_ = 0;
    HostRT &stored = map[surface] = std::move(rt);

    if (!recording_)
      return &stored;

    // Initialize undefined contents to zero, like cleared EDRAM
    if (depth)
    {
      list_->ClearDsv(RtDsv(stored.view), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0);
    }
    else
    {
      static constexpr float kZero[4] = {};
      list_->ClearRtv(RtRtv(stored.view), kZero);
    }

    stored.uniform = true; // Uniform zero, including depth

    return &stored;
  }

  Renderer::ResolvedTexture *Renderer::GetResolvedTexture(uint32_t page, uint32_t guest_format, uint32_t width, uint32_t height, uint32_t slices, bool volume, Scale2 scale, bool keep_16bit)
  {
    const DXGI_FORMAT guest_host_format = ResolveTextureFormat(guest_format);
    const DXGI_FORMAT format = keep_16bit && (guest_host_format == DXGI_FORMAT_R8G8B8A8_UNORM || guest_host_format == DXGI_FORMAT_R10G10B10A2_UNORM) ? DXGI_FORMAT_R16G16B16A16_UNORM : guest_host_format;

    if (format == DXGI_FORMAT_R10G10B10A2_UNORM && width >= 1000 && LogOnce(0x10B1800000000000ull ^ (uint64_t(page) << 8) ^ guest_format))
      REXLOG_INFO("[sst-native] resolve copy into page {:08X}: {}x{} RGB10A2 (texture format {}, from a 16-bit source: {})", page, width, height, guest_format, keep_16bit);
    auto it = resolved_.find(page);

    if (it != resolved_.end())
    {
      ResolvedTexture &t = *it->second;

      if (t.format == format && t.width == width && t.height == height && t.slices == slices && t.volume == volume && t.scale == scale)
        return &t;

      textures_->RemoveExternal(page);
      retired_rts_.push_back({gfx_->LastSubmitted() + 1, t.resource});
    }

    auto t = std::make_unique<ResolvedTexture>();
    t->format = format;
    t->width = width;
    t->height = height;
    t->slices = slices;
    t->volume = volume;
    t->guest_format = guest_format;
    t->scale = scale;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = PxU(width, scale.x);
    desc.Height = PxU(height, scale.y);
    desc.DepthOrArraySize = UINT16(slices);
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    t->state = kShaderRead;
    t->resource = gfx_->CreateTexture(desc, t->state);

    if (!t->resource)
    {
      if (LogOnce(0xAB00000000000000ull ^ page))
        REXLOG_WARN("[sst-native] could not create the {}x{}x{} resolve texture at {:08X}", width, height, slices, page << 12);

      resolved_.erase(page);
      return nullptr;
    }

    {
      t->resource->SetName(std::format("sst resolve texture {:08X} {}x{}x{}", page << 12, width, height, slices));
    }

    // Reuse view slots: one RTV per slice, identity SRV for presentation
    if (it != resolved_.end())
    {
      t->rtvs = it->second->rtvs;
      t->srv = it->second->srv;
    }

    while (t->rtvs.size() < slices)
    {
      if (rt_rtv_next_ >= kRtRtvCount)
        return nullptr;

      t->rtvs.push_back(rt_rtv_next_++);
    }

    if (!t->srv)
      t->srv = AllocateRtSrv();

    for (uint32_t i = 0; i < slices; ++i)
    {
      D3D12_RENDER_TARGET_VIEW_DESC rd = {};
      rd.Format = format;

      if (volume)
      {
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        rd.Texture3D.FirstWSlice = i;
        rd.Texture3D.WSize = 1;
      }
      else
      {
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
      }

      gfx_->WriteRtv(RtRtv(t->rtvs[i]), *t->resource, &rd);
    }

    if (t->srv)
    {
      D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.Format = format;
      sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

      if (volume)
      {
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sd.Texture3D.MipLevels = 1;
      }
      else
      {
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
      }

      gfx_->WriteSrv(t->srv, *t->resource, sd);
    }

    TextureCache::External e;
    e.resource = t->resource.get();
    e.dxgi_format = uint32_t(format);
    e.width = width;
    e.height = height;
    e.slices = slices;
    e.volume = volume;
    textures_->SetExternal(page, e);
    t->ext_resource = t->resource.get();
    REXLOG_INFO("[sst-native] resolve texture {:08X}: {}x{}{} guest format {} -> DXGI {}", page << 12, width, height, slices > 1 ? std::format("x{}", slices) : "", guest_format, uint32_t(format));
    ResolvedTexture *raw = t.get();
    resolved_[page] = std::move(t);
    return raw;
  }

  void Renderer::Resolve(const uint8_t *base, const ResolveCall &c)
  {
    FlushDeferredFrontResolve("another resolve");
    ++stats_.resolves;
    const uint32_t dev = c.device;

    if (!PlausibleAddress(dev))
      return;

    // Destination fetch constant (+0x1C) and copy rectangle
    uint32_t fetch[6] = {};

    if (PlausibleAddress(c.dst_texture))
    {
      for (uint32_t k = 0; k < 6; ++k)
        fetch[k] = be32(base, c.dst_texture + 0x1C + 4 * k);
    }

    int32_t rect[4] = {-1, -1, -1, -1}, point[2] = {-1, -1};

    if (PlausibleAddress(c.src_rect))
    {
      for (int i = 0; i < 4; ++i)
        rect[i] = int32_t(be32(base, c.src_rect + 4 * i));
    }

    if (PlausibleAddress(c.dst_point))
    {
      for (int i = 0; i < 2; ++i)
        point[i] = int32_t(be32(base, c.dst_point + 4 * i));
    }

    const uint32_t which = c.flags & 7; // 0-3: color target, 4: depth
    const uint32_t surface = which == 4 ? be32(base, dev + kDevDepth) : be32(base, dev + kDevRT0 + 4 * (which & 3));
    std::string colour = "none";

    if (PlausibleAddress(c.clear_color))
      colour = std::format("{} {} {} {}", BeFloat(base, c.clear_color), BeFloat(base, c.clear_color + 4), BeFloat(base, c.clear_color + 8), BeFloat(base, c.clear_color + 12));

    const std::string line = std::format("resolve flags {:X} from {} rect {} {} {} {} -> texture {:08X} {} at {} {} level {} slice {} clear colour {} z {}",
                                         c.flags, which == 4 ? "depth" : std::format("RT{}", which & 3), rect[0], rect[1], rect[2], rect[3], c.dst_texture, fetch[0] ? DescribeTexture(fetch) : std::string("(none)"), point[0], point[1], c.level, c.slice, colour, c.clear_z);

    if (rt_trace_.active)
    {
      TraceState(base, dev);
      rt_trace_.lines.push_back("  " + line);
      rt_trace_.lines.push_back("     source surface " + DescribeSurface(base, surface));
    }

    if (capture_active_)
      REXLOG_INFO("[sst-native] capture (before draw {}): {} source {:08X}{}", draw_seq_ + 1, line, surface, scene_surfaces_.count(surface) ? " (scene)" : "");
    else if (LogOnce(0xA700000000000000ull ^ (uint64_t(c.flags) << 40) ^ (fetch[1] & ~0xFFFu) ^ (uint64_t(surface) << 8)) && stats_.resolves_logged++ < 40)
      REXLOG_INFO("[sst-native] {}", line);

    // Resolve copy
    if (!RenderTargetsEnabled())
      return;

    if (!recording_)
      BeginFrame();

    const bool depth = which == 4;
    auto &map = depth ? depth_rts_ : color_rts_;
    auto src_it = map.find(surface);

    if (src_it == map.end() || !src_it->second.srv || (fetch[0] & 3) != 2 || c.level != 0)
    {
      ++stats_.resolves_skipped;

      if (LogOnce(0xAD00000000000000ull ^ (uint64_t(c.flags) << 32) ^ surface))
      {
        REXLOG_INFO("[sst-native] resolve skipped ({}): {}", src_it == map.end() ? "nothing drawn to the source yet" : c.level != 0 ? "mip level"
                                                                                                                                    : "destination",
                    line);
      }

      return;
    }

    HostRT &src = src_it->second;
    const bool stacked = (fetch[1] >> 10) & 1;
    const uint32_t dw = (fetch[2] & 0x1FFF) + 1, dh = ((fetch[2] >> 13) & 0x1FFF) + 1;
    const uint32_t slices = stacked ? (fetch[2] >> 26) + 1 : 1;
    const uint32_t page = (fetch[1] >> 12) & 0x1FFFF;

    // Detect stacked depth shadow maps; apply shadow scale next frame
    if (stacked && depth && shadow_surfaces_.insert(surface).second)
    {
      shadow_surfaces_.insert(be32(base, dev + kDevRT0));
      REXLOG_INFO("[sst-native] shadow map surfaces: depth {:08X}, colour {:08X}", surface, be32(base, dev + kDevRT0));
    }

    // Final smoothed bloom image
    const bool bloom_src = !depth && !stacked && BloomSurface(src, surface);
    bool bloom_final = false;

    if (bloom_src)
    {
      if (!bloom_small_seen_ && bloom_early_pages_.insert(page).second && bloom_final_pages_.erase(page))
        REXLOG_INFO("[sst-native] bloom: {:08X} is also an input of the chain, not its final image", page << 12);

      if (dw * 16 <= width_)
        bloom_small_seen_ = true;
      else if (bloom_small_seen_ && dw * 4 >= width_ && !bloom_early_pages_.count(page) && bloom_final_pages_.insert(page).second)
        REXLOG_INFO("[sst-native] bloom: final image at {:08X} ({}x{}), stored at the frame's size with a smooth upscale", page << 12, dw, dh);

      // Skip black bloom upscaling when bloom is off (~1.3 ms at 1080p)
      bloom_final = !bloom_off_ && sst::cvars::native_bloom_smooth.Get() && bloom_final_pages_.count(page) && dw && dh;
    }

    // Reduce scene depth copy to reader size (DepthCopyShift)
    uint32_t depth_shift = depth && !stacked && dw == width_ && dh == height_ && src.samples == 1 && scene_surfaces_.count(surface) ? DepthCopyShift() : 0;

    // Stacked (3D) depth copies over the backend's 3D texture size (Metal: 2048, e.g. the shadow cascades at 4K) keep the farthest of each 2x2 instead
    if (const uint32_t max3d = gfx_->MaxVolumeSize(); max3d && depth && stacked && src.samples == 1)
    {
      while (depth_shift < 3 && (std::max(PxU(dw, src.scale.x), PxU(dh, src.scale.y)) >> depth_shift) > max3d)
        ++depth_shift;

      if (depth_shift && LogOnce(0x3D5E000000000000ull ^ (uint64_t(page) << 8) ^ depth_shift))
        REXLOG_INFO("[sst-native] resolve: stacked depth {}x{}x{} into {:08X} stored at 1/{} of {}x{} (3D textures are at most {})", dw, dh, slices, page << 12, 1u << depth_shift, PxU(dw, src.scale.x), PxU(dh, src.scale.y), max3d);
    }

    // Smooth bloom at full or half frame size (sst_native_bloom_smooth_half)
    const float bloom_k = sst::cvars::native_bloom_smooth_half.Get() ? 0.5f : 1.0f;
    const Scale2 dst_scale = bloom_final ? Scale2{scale_.x * float(width_) / float(dw) * bloom_k, scale_.y * float(height_) / float(dh) * bloom_k} : depth_shift ? Scale2{src.scale.x / float(1u << depth_shift), src.scale.y / float(1u << depth_shift)}
                                                                                                                                                                 : src.scale;
    ResolvedTexture *dst = GetResolvedTexture(page, fetch[1] & 0x3F, dw, dh, slices, stacked, dst_scale, !depth && src.format == DXGI_FORMAT_R16G16B16A16_UNORM);

    // Treat scene, bloom and full-frame copies as composites, not UI
    {
      const int32_t rw = (rect[0] >= 0 ? rect[2] - rect[0] : int32_t(dw));
      const bool full = !depth && !stacked && (scene_surfaces_.count(surface) || BloomSurface(src, surface) || rw * 10 >= int32_t(width_) * 9);

      if (full)
        composite_pages_.insert(page);
      else
        composite_pages_.erase(page);
    }

    if (!dst)
    {
      ++stats_.resolves_skipped;
      return;
    }

    // Invalidate SceneDirect if its destination texture was replaced
    if (scene_direct_.valid && scene_direct_.page == page && dst->ext_resource != scene_direct_.resource)
      scene_direct_.valid = false;

    // Source rectangle (default: destination size) and destination point
    const int32_t sx0 = rect[0] >= 0 ? rect[0] : 0, sy0 = rect[1] >= 0 ? rect[1] : 0;
    const int32_t sx1 = rect[0] >= 0 ? rect[2] : int32_t(dw), sy1 = rect[1] >= 0 ? rect[3] : int32_t(dh);
    const int32_t px = point[0] >= 0 ? point[0] : 0, py = point[1] >= 0 ? point[1] : 0;
    D3D12_RECT dr = {std::max<LONG>(px, 0), std::max<LONG>(py, 0), std::min<LONG>(px + (sx1 - sx0), LONG(dw)), std::min<LONG>(py + (sy1 - sy0), LONG(dh))};
    const uint32_t slice = std::min(c.slice, slices - 1);

    // Time scene depth and color/FXAA resolves separately from draws
    if (pass_pair_ != 5 && (scene_surfaces_.count(surface) || scene_surfaces_.count(be32(base, dev + kDevRT0))))
    {
      MarkPass(surface, src.width, src.height, 5);
      pass_pair_ = 5;
    }

    // Merge known split scene resolves (0-779, 779-1558) with no intervening draws; copy both halves on the first resolve.
    D3D12_RECT copy = dr;
    bool skip_copy = false;

    if (sst::cvars::native_merge_split_resolves.Get() && !stacked && !bloom_final && sx0 == px && sy0 == py && dr.top == 0 && dr.bottom == LONG(dh) &&
        LONG(src.width) >= LONG(dw) && LONG(src.height) >= LONG(dh) && scene_surfaces_.count(surface))
    {
      const uint64_t key = (uint64_t(page) << 32) ^ surface ^ (depth ? (1ull << 63) : 0);

      if (dr.left == 0 && dr.right < LONG(dw))
      {
        split_left_ = {key, dr.right, stats_.drawn, true};
        split_widened_.valid = split_pairs_.count(key) != 0;

        if (split_widened_.valid)
        {
          copy = {0, 0, LONG(dw), LONG(dh)};
          split_widened_ = {key, dr.right, stats_.drawn, true};
        }
      }
      else if (dr.left > 0 && dr.right == LONG(dw))
      {
        if (split_left_.valid && split_left_.key == key && split_left_.split == dr.left && split_left_.drawn == stats_.drawn && split_pairs_.insert(key).second)
          REXLOG_INFO("[sst-native] resolves: {:08X} -> {:08X} comes in halves split at x {} - copied whole from the left half on", surface, page << 12, dr.left);

        skip_copy = split_widened_.valid && split_widened_.key == key && split_widened_.split == dr.left && split_widened_.drawn == stats_.drawn;
        split_left_.valid = split_widened_.valid = false;

        if (skip_copy)
          ++stats_.resolves_merged;
      }
    }

    // Store red/blue swapped for zyxw fetch swizzles, matching Xbox resolves
    const uint32_t dst_swizzle = (fetch[3] >> 1) & 0xFFF;
    const bool swap_rb = !depth && (dst_swizzle & 7) == 2 && ((dst_swizzle >> 6) & 7) == 0;

    // Finish SceneDirect before overwriting its page, except skipped split halves
    if (scene_direct_.valid && scene_direct_.page == page && !skip_copy)
      EndSceneDirect("another resolve into its page", SceneEnd::kCopy);

    // Replace uniform copies with destination clears; skip if already equal
    const bool uniform_copy = !skip_copy && !bloom_final && src.uniform && sst::cvars::native_uniform_copies.Get() && !dst->rtvs.empty() &&
                              (depth ? dst->format == DXGI_FORMAT_R32_FLOAT : (ZeroValue(src.uniform_value) || (src.format == dst->format && !swap_rb)));

    if (uniform_copy)
    {
      float v[4] = {src.uniform_value[0], depth ? 0.0f : src.uniform_value[1], depth ? 0.0f : src.uniform_value[2], depth ? 0.0f : src.uniform_value[3]};
      const D3D12_RECT to = Scaled(copy, dst_scale);
      const D3D12_RECT all = Scaled({0, 0, LONG(dw), LONG(dh)}, dst->scale);

      if (dst->uniform.size() < slices)
        dst->uniform.resize(slices);

      ResolvedTexture::Uniform &u = dst->uniform[slice];

      if (u.valid && SameValue(u.v, v))
        ++stats_.uniform_copies_skipped;
      else if (to.right > to.left && to.bottom > to.top)
      {
        if (dst->state != D3D12_RESOURCE_STATE_RENDER_TARGET)
        {
          list_->Barrier(*dst->resource, dst->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
          dst->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }

        list_->ClearRtv(RtRtv(dst->rtvs[slice]), v, &to, 1);
        list_->Barrier(*dst->resource, D3D12_RESOURCE_STATE_RENDER_TARGET, kShaderRead);
        dst->state = kShaderRead;

        if (Covers(to, all))
        {
          u.valid = true;
          std::memcpy(u.v, v, sizeof(u.v));
        }
        else if (u.valid && !SameValue(u.v, v))
          u.valid = false;

        ++stats_.uniform_copies;
      }

      PointPage(page, *dst, dst->resource.get(), false);
      skip_copy = true;

      if (LogOnce(0x0F1F000000000000ull ^ (uint64_t(depth) << 40) ^ (uint64_t(dw) << 20) ^ dh))
        REXLOG_INFO("[sst-native] resolve: a {}x{} {} holding one value everywhere ({}) into {:08X} {}x{}: cleared instead of copied (sst_native_uniform_copies)", src.width, src.height, depth ? "depth" : "colour",
                    depth ? std::format("z {}", v[0]) : std::format("{} {} {} {}", v[0], v[1], v[2], v[3]), page << 12, dw, dh);
    }
    else if (!skip_copy || bloom_final)
      dst->Ununiform(slice);

    // Flush source clears affecting the read region
    {
      const D3D12_RECT read = Scaled({std::max<LONG>(sx0 + (copy.left - px), 0), std::max<LONG>(sy0 + (copy.top - py), 0), std::min<LONG>(sx0 + (copy.right - px), src.width), std::min<LONG>(sy0 + (copy.bottom - py), src.height)}, src.scale);

      if (!skip_copy)
        FlushRectClears(src, &read);
    }

    if (!uniform_copy)
      SetRTState(src, kShaderRead, false);

    // Defer front-buffer copy
    if (!skip_copy && !depth && !stacked && !bloom_final && !front_defer_off_ && sst::cvars::native_present_from_target.Get() && front_pages_.count(page) &&
        src.samples == 1 && dw == width_ && dh == height_ && sx0 == 0 && sy0 == 0 && px == 0 && py == 0 && dr.left == 0 && dr.top == 0 && dr.right == LONG(dw) &&
        dr.bottom == LONG(dh) && src.width >= dw && src.height >= dh && src.scale == dst->scale && !scene_surfaces_.count(surface))
    {
      deferred_front_ = {true, page, surface, swap_rb};
      dst->rb_swapped = swap_rb;
      dst->UnuniformAll();
      skip_copy = true;
    }
    else
      front_skipped_.erase(page);

    // SceneDirect: sample the scene target instead of copying when size, format and scale match (full copy, no FXAA/MSAA; fetch handles swapping).
    if (!skip_copy && !bloom_final && !depth && !stacked && !depth_shift && textures_ && sst::cvars::native_scene_direct.Get() && scene_surfaces_.count(surface) && src.samples == 1 && !fxaa_ &&
        src.format == dst->format && src.scale == dst->scale && src.width == dw && src.height == dh && dst->slices == 1 && !dst->rtvs.empty() && sx0 == px && sy0 == py &&
        copy.left == 0 && copy.top == 0 && copy.right == LONG(dw) && copy.bottom == LONG(dh))
    {
      // Only one SceneDirect page at a time
      if (scene_direct_.valid && (scene_direct_.page != page || scene_direct_.surface != surface || scene_direct_.resource != src.resource.get()))
        EndSceneDirect("another scene copy", SceneEnd::kCopy);

      scene_direct_ = {true, page, surface, swap_rb, src.resource.get()};
      PointPage(page, *dst, src.resource.get(), swap_rb);
      dst->UnuniformAll();
      skip_copy = true;
      ++stats_.scene_direct;

      static bool s_logged = false;

      if (!s_logged)
      {
        s_logged = true;
        REXLOG_INFO("[sst-native] 3D scene: {:08X} ({}x{}) sampled directly by the draws reading its copy {:08X}, the copy not made (sst_native_scene_direct){}", surface, src.width, src.height, page << 12,
                    swap_rb ? "; red / blue: the page's fetch expects them swapped, its view swaps them" : "");
      }
    }

    if (!skip_copy && dst->state != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
      list_->Barrier(*dst->resource, dst->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
      dst->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    dst->rb_swapped = swap_rb;

    if (bloom_final)
    {
      const Scale2 k = src.scale;
      const D3D12_RECT src_host = {Px(sx0 + (dr.left - px), k.x), Px(sy0 + (dr.top - py), k.y), Px(sx0 + (dr.right - px), k.x), Px(sy0 + (dr.bottom - py), k.y)};
      BlitSmooth(src.srv, src_host, RtRtv(dst->rtvs[slice]), dst->format, Scaled(dr, dst_scale), swap_rb);
    }
    else if (!skip_copy)
    {
      const Scale2 k = src.scale;
      const D3D12_RECT host = Scaled(copy, k);

      // Apply FXAA to scene color resolves before UI
      const bool fxaa = fxaa_ && !depth && !stacked && src.samples == 1 && scene_surfaces_.count(surface);

      if (depth_shift)
        Blit(src.srv, Px(sx0 + (copy.left - px), k.x), Px(sy0 + (copy.top - py), k.y), RtRtv(dst->rtvs[slice]), dst->format, Scaled(copy, dst_scale), false, 0.0f, 0x100u | (depth_shift << 10));
      else
        Blit(src.srv, Px(sx0 + (copy.left - px), k.x), Px(sy0 + (copy.top - py), k.y), RtRtv(dst->rtvs[slice]), dst->format, host, swap_rb, 0.0f, src.samples | (depth ? 0x100u : 0u), fxaa);
    }

    if (!skip_copy)
    {
      list_->Barrier(*dst->resource, D3D12_RESOURCE_STATE_RENDER_TARGET, kShaderRead);
      dst->state = kShaderRead;
    }

    // Restore the page's own texture after copying
    if ((!skip_copy || bloom_final) && !uniform_copy)
      PointPage(page, *dst, dst->resource.get(), false);

    // Track full-size single-layer scene depth for glow occlusion
    if (depth && !stacked && dst->width == width_ && dst->height == height_)
    {
      scene_depth_page_ = page;
      scene_depth_frame_ = submitted_;
    }

    // Keep uniform sources unchanged and SceneDirect sources readable
    if (!uniform_copy && !IsSceneDirect(src))
      SetRTState(src, depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, false);

    ++stats_.resolves_done;

    // Post-copy clears: 0x100 color, 0x200 depth/stencil
    const D3D12_RECT sr = {std::max(sx0, 0), std::max(sy0, 0), std::min<LONG>(sx1, src.width), std::min<LONG>(sy1, src.height)};

    if (sr.right > sr.left && sr.bottom > sr.top)
    {
      if ((c.flags & 0x100) && !depth)
      {
        float col[4] = {0, 0, 0, 0};

        if (PlausibleAddress(c.clear_color) && !(bloom_off_ && bloom_src)) // Keep glow targets black with BLOOM OFF
        {
          for (int i = 0; i < 4; ++i)
            col[i] = BeFloat(base, c.clear_color + 4 * i);
        }

        HostRT::RectClear rc = {};
        rc.rect = Scaled(sr, src.scale);
        std::memcpy(rc.color, col, sizeof(col));
        DeferRectClear(src, rc);
      }

      if (c.flags & 0x200)
      {
        const uint32_t ds = be32(base, dev + kDevDepth);
        auto dit = depth_rts_.find(ds);

        if (dit != depth_rts_.end())
        {
          HostRT &d = dit->second;
          const D3D12_RECT dsr = {sr.left, sr.top, std::min<LONG>(sr.right, d.width), std::min<LONG>(sr.bottom, d.height)};

          if (dsr.right > dsr.left && dsr.bottom > dsr.top)
          {
            HostRT::RectClear rc = {};
            rc.rect = Scaled(dsr, d.scale);
            rc.flags = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
            rc.z = std::clamp(c.clear_z, 0.0f, 1.0f);
            DeferRectClear(d, rc);
          }
        }
      }
    }

    // Last full-size color resolve is the front buffer
    if (!depth && !stacked && dw == width_ && dh == height_)
      present_page_ = page;
  }

  // Flush deferred front copy before its source changes or its copy is read
  void Renderer::FlushDeferredFrontResolve(const char *why)
  {
    if (!deferred_front_.valid)
      return;

    const DeferredFront f = deferred_front_;
    deferred_front_.valid = false;

    if (!recording_ || !list_)
    {
      front_skipped_.insert(f.page); // No open frame: mark uncopied; later sampling disables deferral
      return;
    }
    auto sit = color_rts_.find(f.surface);
    auto dit = resolved_.find(f.page);

    if (sit == color_rts_.end() || dit == resolved_.end() || !sit->second.srv || dit->second->rtvs.empty())
      return;

    HostRT &src = sit->second;
    ResolvedTexture &dst = *dit->second;
    SetRTState(src, kShaderRead, false); // Leave post-resolve clears pending until after the copy

    if (dst.state != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
      list_->Barrier(*dst.resource, dst.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
      dst.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    Blit(src.srv, 0, 0, RtRtv(dst.rtvs[0]), dst.format, Scaled({0, 0, LONG(dst.width), LONG(dst.height)}, dst.scale), f.swap_rb, 0.0f, 1u);
    list_->Barrier(*dst.resource, D3D12_RESOURCE_STATE_RENDER_TARGET, kShaderRead);
    dst.state = kShaderRead;
    dst.UnuniformAll();
    SetRTState(src, D3D12_RESOURCE_STATE_RENDER_TARGET, false);
    front_skipped_.erase(f.page);
    ++stats_.front_copies_run_late;

    if (LogOnce(0xF20E000000000000ull ^ uint64_t(std::hash<std::string_view>{}(why) & 0xFFFFFFull)))
      REXLOG_INFO("[sst-native] front-buffer copy run after all ({} before the present)", why);
  }

  // The present: the game's finished target goes to the output slot, the slot's texture becomes the target. False: copy as before
  bool Renderer::SwapPresent(HostRT &rt)
  {
    if (!sst::cvars::native_present_swap.Get() || present_swap_off_ || sst::gpu::Api() != sst::gpu::kApiVulkan)
    {
      present_swap_wanted_ = false;
      return false;
    }

    const bool fits = rt.format == DXGI_FORMAT_R8G8B8A8_UNORM && rt.samples == 1 && !rt.depth && std::fabs(gamma_ - 1.0f) < 0.001f;

    if (!fits)
    {
      present_swap_wanted_ = false;
      return false;
    }

    present_swap_wanted_ = true; // the slots get 8-bit textures as they come up
    gfx::Texture *out = outputs_[target_].get();

    if (!out || !rt.resource || !rt.srv || !output_srv_[target_] || output_format_[target_] != uint32_t(DXGI_FORMAT_R8G8B8A8_UNORM) || out->desc.Width != rt.resource->desc.Width || out->desc.Height != rt.resource->desc.Height ||
        IsSceneDirect(rt) || rt.swapped_out)
    {
      // The first frames: the slots still get their 8-bit textures
      if (++present_swap_misses_ == 300)
        REXLOG_WARN("[sst-native] present: 300 frames copied instead of trading textures: slot format {} srv {}, sizes {}x{} / {}x{}, target srv {}, scene shown directly {}, old picture still out {}", output_format_[target_], output_srv_[target_],
                    out ? out->desc.Width : 0, out ? out->desc.Height : 0, rt.resource ? rt.resource->desc.Width : 0, rt.resource ? rt.resource->desc.Height : 0, rt.srv, IsSceneDirect(rt), rt.swapped_out);

      return false;
    }

    SetRTState(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, false); // Both are render targets now; EndFrame makes the slot's a copy source

    {
      std::lock_guard lock(slot_mutex_);
      std::swap(rt.resource, outputs_[target_]);

      // RtRtv(v) is kOutputs + v; for one of the first slots v wraps round, and comes out right again
      const uint32_t view = RtRtv(rt.view);
      rt.view = output_view_[target_] - RtRtv(0);
      output_view_[target_] = view;
      std::swap(rt.srv, output_srv_[target_]);
    }

    rt.uniform = false;

    // The game's own front-buffer resolve asks for the target to be cleared after it. Clears waiting stay the target's, for its new texture; once they cover all of it the old picture isn't needed
    const D3D12_RECT all = Scaled({0, 0, LONG(rt.width), LONG(rt.height)}, rt.scale);
    rt.swapped_out = rt.pending_clears.empty() || !CoverAll(rt.pending_clears, all.right, all.bottom);
    ++stats_.present_swaps;
    present_swap_from_ = int(target_);
    bound_targets_ = 0;

    if (LogOnce(0x5A4B000000000000ull))
      REXLOG_INFO("[sst-native] present: the game's finished target goes to the screen itself, without a copy (sst_native_present_swap)");

    return true;
  }

  // Something draws on, or reads, the frame before: put its picture into the target's new texture
  void Renderer::RefillSwapped(HostRT &rt)
  {
    rt.swapped_out = false;

    if (present_swap_from_ < 0 || !recording_ || !list_)
      return;

    const uint32_t from = uint32_t(present_swap_from_);

    // The slot has moved on: only possible if the target wasn't used for several frames
    if (from == target_ || !outputs_[from] || !output_srv_[from] || output_format_[from] != uint32_t(rt.format))
      return;

    if (rt.state != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
      list_->Barrier(*rt.resource, rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
      rt.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    list_->Barrier(*outputs_[from], D3D12_RESOURCE_STATE_COPY_SOURCE, kShaderRead);
    Blit(output_srv_[from], 0, 0, RtRtv(rt.view), rt.format, Scaled({0, 0, LONG(rt.width), LONG(rt.height)}, rt.scale), false, 0.0f, 1u);
    list_->Barrier(*outputs_[from], kShaderRead, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bound_targets_ = 0;

    if (++present_swap_refills_ <= 8 || present_swap_refills_ == 60)
      REXLOG_INFO("[sst-native] present: the target's last picture was needed after all, copied back ({} so far){}", present_swap_refills_, present_swap_refills_ == 60 ? "; sst_native_present_swap off for this session" : "");

    // A part of the game that draws on: the copy was no dearer
    if (present_swap_refills_ >= 60)
      present_swap_off_ = true;
  }

  // Set the texture sampled by a cached page
  void Renderer::PointPage(uint32_t page, ResolvedTexture &t, gfx::Texture *resource, bool swap)
  {
    if (!textures_ || !resource || (t.ext_resource == resource && t.ext_swap == swap))
      return;

    TextureCache::External e;
    e.resource = resource;
    e.dxgi_format = uint32_t(t.format);
    e.width = t.width;
    e.height = t.height;
    e.slices = t.slices;
    e.volume = t.volume;
    e.swap_rb = swap;
    textures_->SetExternal(page, e);
    t.ext_resource = resource;
    t.ext_swap = swap;
  }

  // End SceneDirect before target changes: swap textures for full overwrite, copy for partial changes.
  void Renderer::EndSceneDirect(const char *why, SceneEnd how)
  {
    if (!scene_direct_.valid)
      return;

    const SceneDirect s = scene_direct_;
    scene_direct_.valid = false;
    auto sit = color_rts_.find(s.surface);
    auto dit = resolved_.find(s.page);

    if (dit == resolved_.end())
      return;

    ResolvedTexture &dst = *dit->second;

    if (sit == color_rts_.end() || sit->second.resource.get() != s.resource || dst.ext_resource != s.resource || dst.rtvs.empty() || !sit->second.srv)
    {
      // Target gone; restore the page's own texture
      PointPage(s.page, dst, dst.resource.get(), false);
      return;
    }

    HostRT &src = sit->second;
    const D3D12_RECT all = Scaled({0, 0, LONG(src.width), LONG(src.height)}, src.scale);
    const bool whole = how == SceneEnd::kWhole || (how == SceneEnd::kAuto && !src.pending_clears.empty() && CoverAll(src.pending_clears, all.right, all.bottom));
    const bool same = src.format == dst.format && dst.slices == 1 && !dst.volume && src.samples == 1 && dst.width == src.width && dst.height == src.height && dst.scale == src.scale;

    if (whole && same)
    {
      // Swap view slots with textures to preserve in-flight descriptors
      std::swap(src.resource, dst.resource);
      std::swap(src.view, dst.rtvs[0]);
      std::swap(src.srv, dst.srv);
      std::swap(src.state, dst.state);
      src.uniform = false;
      dst.UnuniformAll();
      dst.rb_swapped = false; // Native color order; ext_swap handles the fetch swizzle
      bound_targets_ = 0;
      ++stats_.scene_direct_swaps;
      return;
    }

    if (!recording_)
      BeginFrame();

    if (!recording_ || !list_)
    {
      PointPage(s.page, dst, dst.resource.get(), false); // No frame: retain existing contents
      return;
    }

    SetRTState(src, kShaderRead, false);

    if (dst.state != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
      list_->Barrier(*dst.resource, dst.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
      dst.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    Blit(src.srv, 0, 0, RtRtv(dst.rtvs[0]), dst.format, Scaled({0, 0, LONG(dst.width), LONG(dst.height)}, dst.scale), s.swap_rb, 0.0f, 1u);
    list_->Barrier(*dst.resource, D3D12_RESOURCE_STATE_RENDER_TARGET, kShaderRead);
    dst.state = kShaderRead;
    dst.rb_swapped = s.swap_rb;
    dst.UnuniformAll();
    PointPage(s.page, dst, dst.resource.get(), false);
    ++stats_.scene_direct_copies;

    if (LogOnce(0x5CED000000000000ull ^ uint64_t(std::hash<std::string_view>{}(why) & 0xFFFFFFull)))
      REXLOG_INFO("[sst-native] 3D scene: its copy made after all ({}: the target changes in part)", why);
  }

  // Frame resources

  uint32_t Renderer::UsableSamples(DXGI_FORMAT format, uint32_t samples)
  {
    while (samples > 1)
    {
      const uint32_t key = (uint32_t(format) << 8) | samples;
      auto it = msaa_support_.find(key);

      if (it == msaa_support_.end())
      {
        const bool ok = gfx_->SupportsSamples(format, samples);
        it = msaa_support_.emplace(key, ok ? 1u : 0u).first;

        if (!ok)
          REXLOG_WARN("[sst-native] {}x MSAA not supported for DXGI format {}", samples, uint32_t(format));
      }

      if (it->second)
        return samples;

      samples /= 2;
    }

    return 1;
  }

  bool Renderer::Frame16Supported()
  {
    if (frame16_supported_ < 0)
    {
      frame16_supported_ = gfx_->SupportsSamples(DXGI_FORMAT_R16G16B16A16_UNORM, 1) ? 1 : 0;

      if (!frame16_supported_)
        REXLOG_INFO("[sst-native] the GPU can't render to 16-bit UNORM targets: the final image stays 8-bit");
    }

    return frame16_supported_ == 1;
  }

  // Scale scene depth to reader size (full, half or quarter) after 300 frames without larger readers; increase next frame as needed. Keep farthest of 4 texels (blit.ps).
  void Renderer::NoteSceneDepthReader(uint32_t width)
  {
    if (uint64_t(width) * 2 > width_)
    {
      if (depth_copy_shift_ && depth_copy_full_frame_ + 300 <= submitted_)
        REXLOG_INFO("[sst-native] scene depth copy: read by a {}-wide target - back to the frame's size", width);

      depth_copy_full_frame_ = submitted_;
    }
    else if (uint64_t(width) * 4 > width_)
      depth_copy_half_frame_ = submitted_;
  }

  uint32_t Renderer::DepthCopyShift()
  {
    uint32_t shift = 0;

    if (sst::cvars::native_depth_copy_reduce.Get())
      shift = submitted_ - depth_copy_full_frame_ < 300 ? 0 : submitted_ - depth_copy_half_frame_ < 300 ? 1
                                                                                                        : 2;

    if (shift != depth_copy_shift_)
    {
      static uint32_t s_logged = 0;

      if (s_logged++ < 8)
        REXLOG_INFO("[sst-native] scene depth copy: now {} of the frame's size (what samples it is no larger)", shift == 0 ? "all" : shift == 1 ? "1/2"
                                                                                                                                                : "1/4");

      depth_copy_shift_ = shift;
    }

    return shift;
  }

  // Bloom chain: quarter-size 320x180 down to 20x11, excluding scene/shadow targets
  bool Renderer::BloomSurface(const HostRT &rt, uint32_t surface) const
  {
    if (rt.depth || scene_surfaces_.count(surface) || shadow_surfaces_.count(surface))
      return false;

    return BloomShape(rt.width, rt.height);
  }

  // After Burner heat shimmer: 320x240 scene distortion offsets
  bool Renderer::ShimmerSurface(const HostRT &rt, uint32_t surface) const
  {
    if (rt.depth || scene_surfaces_.count(surface) || shadow_surfaces_.count(surface))
      return false;

    return rt.width == 320 && rt.height == 240;
  }

  // Bloom-sized target matching frame aspect
  bool Renderer::BloomShape(uint32_t width, uint32_t height) const
  {
    if (width > 320 || width < 16)
      return false;

    const int64_t aspect = int64_t(width) * height_ - int64_t(height) * width_;
    return std::abs(aspect) <= int64_t(width_) * 2;
  }

  // Select cached surface scale: shadow, scene (RB_SURFACE_INFO bits 16-17), bloom or UI/output
  Scale2 Renderer::SurfaceScale(const uint8_t *base, uint32_t dev, uint32_t color, uint32_t depth)
  {
    if ((color && shadow_surfaces_.count(color)) || (depth && shadow_surfaces_.count(depth)))
      return shadow_scale_;

    const bool msaa = (be32(base, dev + 0x2880) >> 16) & 3;

    if (msaa)
    {
      if (color && scene_surfaces_.insert(color).second)
        REXLOG_INFO("[sst-native] 3D scene surface {:08X}", color);

      if (depth)
        scene_surfaces_.insert(depth);
    }

    if ((color && scene_surfaces_.count(color)) || (depth && scene_surfaces_.count(depth)))
      return scene_scale_;

    if (color && !msaa && PlausibleAddress(color))
    {
      const uint32_t size = be32(base, color + 0x24);

      if (BloomShape((size >> 18) + 1, ((size >> 3) & 0x7FFF) + 1))
        return bloom_scale_;
    }

    return scale_;
  }

  // Resize frame output/depth at current scale; retire old textures after GPU completion. Requires slot_mutex_ (Acquire reads output_scale_).
  bool Renderer::ApplyScale()
  {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = PxU(width_, scale_.x);
    desc.Height = PxU(height_, scale_.y);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;

    const DXGI_FORMAT want = present_swap_wanted_ ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT(output_format_[target_]);

    if (output_scale_[target_] != scale_ || uint32_t(want) != output_format_[target_])
    {
      desc.Format = want;
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      gfx::TextureRef output = gfx_->CreateTexture(desc, D3D12_RESOURCE_STATE_COPY_SOURCE);

      if (!output)
      {
        REXLOG_ERROR("[sst-native] could not create a {}x{} output", desc.Width, desc.Height);
        scale_ = output_scale_[target_];
        return false;
      }

      retired_rts_.push_back({gfx_->LastSubmitted() + 1, outputs_[target_]});
      outputs_[target_] = output;
      gfx_->WriteRtv(OutRtv(), *output, nullptr);
      output_format_[target_] = uint32_t(want);

      // To be sampled once it is a render target of the game's: native_present_swap
      if (want == DXGI_FORMAT_R8G8B8A8_UNORM)
      {
        if (!output_srv_[target_])
          output_srv_[target_] = AllocateRtSrv();

        if (output_srv_[target_])
        {
          D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
          sd.Format = want;
          sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
          sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
          sd.Texture2D.MipLevels = 1;
          gfx_->WriteSrv(output_srv_[target_], *output, sd);
        }
      }

      output_scale_[target_] = scale_;
    }

    if (depth_scale_ != scale_)
    {
      desc.Format = kDepthFormat;
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
      D3D12_CLEAR_VALUE clear = {};
      clear.Format = kDepthFormat;
      clear.DepthStencil.Depth = 1.0f;

      if (gfx::TextureRef depth = gfx_->CreateTexture(desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear))
      {
        retired_rts_.push_back({gfx_->LastSubmitted() + 1, depth_});
        depth_ = depth;
        gfx_->WriteDsv(kOutputDsv, *depth_, nullptr);
        depth_scale_ = scale_;
      }
    }

    return true;
  }

  // Clears

  void Renderer::Clear(const uint8_t *base, uint32_t device, uint32_t flags, uint32_t color, float z, uint32_t stencil)
  {
    PhaseClock clk(prof_, kPhClear);
    FlushDeferredFrontResolve("a clear");

    if (rt_trace_.active)
    {
      TraceState(base, device);
      rt_trace_.lines.push_back(std::format("  clear flags {:X} colour {:08X} z {} stencil {}", flags, color, z, stencil));
    }

    ++stats_.clears;
    ++stats_.clear_flags[flags];

    if (!recording_)
      BeginFrame();

    const uint32_t rt0 = be32(base, device + kDevRT0);

    if (RenderTargetsEnabled())
    {
      // Xbox clear flags: TARGET0-3 = 0x1-0x8, ZBUFFER = 0x10, STENCIL = 0x20 (drops 0xF0 without depth). Area uses viewport/scissor (PA_SC_WINDOW_SCISSOR).
      const uint32_t tl = be32(base, device + kDevScissorTL), br = be32(base, device + kDevScissorBR);
      const LONG x0 = LONG(tl & 0x7FFF), y0 = LONG((tl >> 16) & 0x7FFF);
      const LONG x1 = LONG(br & 0x7FFF), y1 = LONG((br >> 16) & 0x7FFF);
      uint32_t vw = 0, vh = 0;

      if (Reg(base, device, PA_CL_VTE_CNTL) & 1)
      {
        const float xs = std::fabs(RegF(base, device, PA_CL_VPORT_XSCALE));
        const float ys = std::fabs(RegF(base, device, PA_CL_VPORT_YSCALE));
        const float xo = RegF(base, device, PA_CL_VPORT_XOFFSET);
        const float yo = RegF(base, device, PA_CL_VPORT_YOFFSET);

        if (std::isfinite(xs + ys + xo + yo) && xs < 8192 && ys < 8192)
        {
          vw = uint32_t(std::max(0.0f, std::ceil(xo + xs)));
          vh = uint32_t(std::max(0.0f, std::ceil(yo + ys)));
        }
      }

      const uint32_t clear_ds = be32(base, device + kDevDepth);
      const Scale2 rs = SurfaceScale(base, device, rt0, clear_ds);
      const uint32_t samples = (scene_surfaces_.count(rt0) || scene_surfaces_.count(clear_ds)) ? msaa_ : 1;

      auto area = [&](const HostRT &rt)
      {
        D3D12_RECT r = {0, 0, LONG(rt.width), LONG(rt.height)};

        if (x1 > x0 && y1 > y0)
          r = {std::min(x0, r.right), std::min(y0, r.bottom), std::min(x1, r.right), std::min(y1, r.bottom)};

        return Scaled(r, rt.scale);
      };

      if ((flags & 0xF) && rt0)
      {
        if (HostRT *c = GetHostRT(base, rt0, false, rs, samples, vw, vh))
        {
          float col[4] = {float((color >> 16) & 0xFF) / 255.0f, float((color >> 8) & 0xFF) / 255.0f, float(color & 0xFF) / 255.0f, float((color >> 24) & 0xFF) / 255.0f};

          if (bloom_off_ && BloomSurface(*c, rt0))
            col[0] = col[1] = col[2] = col[3] = 0;

          const D3D12_RECT r = area(*c);
          const bool whole = Covers(r, Scaled({0, 0, LONG(c->width), LONG(c->height)}, c->scale));

          // End SceneDirect before clearing; swap textures for full coverage
          if (IsSceneDirect(*c))
            EndSceneDirect("a clear of its target", whole ? SceneEnd::kWhole : SceneEnd::kAuto);

          // Skip clears when the target already holds the value
          if (whole && c->uniform && SameValue(c->uniform_value, col) && c->pending_clears.empty() && sst::cvars::native_uniform_copies.Get())
            ++stats_.uniform_clears_skipped;
          else
          {
            // Its old picture isn't needed: the texture from the screen will do
            if (whole)
              c->swapped_out = false;

            DropRectClears(*c, r, D3D12_CLEAR_FLAGS(0));
            SetRTState(*c, D3D12_RESOURCE_STATE_RENDER_TARGET);

            if (r.right > r.left && r.bottom > r.top)
            {
              list_->ClearRtv(RtRtv(c->view), col, &r, 1);
              NoteUniform(*c, r, col);
            }
          }
        }
      }

      const uint32_t ds = be32(base, device + kDevDepth);

      if ((flags & 0x30) && ds)
      {
        if (HostRT *d = GetHostRT(base, ds, true, rs, samples, vw, vh))
        {
          D3D12_CLEAR_FLAGS cf = D3D12_CLEAR_FLAGS(0);

          if (flags & 0x10)
            cf |= D3D12_CLEAR_FLAG_DEPTH;

          if (flags & 0x20)
            cf |= D3D12_CLEAR_FLAG_STENCIL;

          DropRectClears(*d, area(*d), cf);
          SetRTState(*d, D3D12_RESOURCE_STATE_DEPTH_WRITE);

          const D3D12_RECT r = area(*d);

          if (r.right > r.left && r.bottom > r.top)
          {
            list_->ClearDsv(RtDsv(d->view), cf, std::clamp(z, 0.0f, 1.0f), uint8_t(stencil), &r, 1);

            if (cf & D3D12_CLEAR_FLAG_DEPTH)
            {
              const float v[4] = {std::clamp(z, 0.0f, 1.0f), 0, 0, 0};
              NoteUniform(*d, r, v);
            }
          }

          // Copy scene depth to glow layer (sst_native_glow_occlusion)
          if ((flags & 0x10) && z == 0.0f && rt0 && sst::cvars::native_glow_occlusion.Get() && scene_depth_frame_ == submitted_ && !scene_surfaces_.count(ds))
          {
            auto cit = color_rts_.find(rt0);
            auto rit = resolved_.find(scene_depth_page_);

            // Also After Burner shimmer (320x240, sst_native_shimmer_occlusion)
            // Skip glow depth when BLOOM is OFF
            if (cit != color_rts_.end() && rit != resolved_.end() &&
                ((BloomSurface(cit->second, rt0) && !bloom_off_) || (sst::cvars::native_shimmer_occlusion.Get() && ShimmerSurface(cit->second, rt0))) &&
                cit->second.width == d->width && cit->second.height == d->height)
            {
              NoteSceneDepthReader(d->width);
              FillGlowDepth(*d, *rit->second);
            }
          }
        }
      }

      return;
    }

    if (stats_.clear_logged++ < 12)
      REXLOG_INFO("[sst-native] clear flags {:X} colour {:08X} z {} stencil {} RT0 {:08X} [{:08X}]", flags, color, z, stencil, rt0, rt0 ? be32(base, rt0 + 0x24) : 0);

    if (rt0)
    {
      // Auto mode: use known target classification; viewport only for unseen targets
      bool selected;

      if (sst::cvars::native_rt.Get() == "auto" && main_rts_.count(rt0))
        selected = true;
      else if (sst::cvars::native_rt.Get() == "auto" && other_rts_.count(rt0))
        selected = false;
      else
        selected = RenderTargetSelected(base, device, be32(base, rt0 + 0x24));

      if (!selected)
        return;
    }

    // Xbox TARGET0-3 = 0x10-0x80; clear helper masks 0xF0 before depth/stencil (low bits)
    if ((flags & 0xF0) && rt0)
    {
      const float c[4] = {float((color >> 16) & 0xFF) / 255.0f, float((color >> 8) & 0xFF) / 255.0f, float(color & 0xFF) / 255.0f, float((color >> 24) & 0xFF) / 255.0f};
      list_->ClearRtv(OutRtv(), c);
    }

    D3D12_CLEAR_FLAGS ds = D3D12_CLEAR_FLAGS(0);

    if (flags & 0x3)
      ds |= D3D12_CLEAR_FLAG_DEPTH;

    if (flags & 0x4)
      ds |= D3D12_CLEAR_FLAG_STENCIL;

    if (ds & D3D12_CLEAR_FLAG_DEPTH)
      last_depth_clear_ = std::clamp(z, 0.0f, 1.0f);

    if (ds)
      list_->ClearDsv(kOutputDsv, ds, std::clamp(z, 0.0f, 1.0f), uint8_t(stencil));
  }
}