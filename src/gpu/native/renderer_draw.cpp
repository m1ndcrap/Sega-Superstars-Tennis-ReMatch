// Renderer::Draw and its stages; vertex input and other caches use separate renderer_* files

#include "gpu/native/shadow_skip.h"
#include "game/heap_frees.h"
#include "game/court_data.h"
#include "game/mode.h"
#include "gpu/native/draw_context.h"
#include "gpu/native/guest_watch.h"
#include "gpu/native/renderer_debug.h"
#include "input/controls.h"
#include "movie/movie_state.h"
#include "input/touch_controls.h"
#include "menu/video_settings.h"

#include "platform/cvars.h"

#include <bitset>

SST_CVAR_DECLARE(bool, main_menu_movie_right);
SST_CVAR_DECLARE(double, main_menu_swoosh_dx);
SST_CVAR_DECLARE(bool, native_wait_for_textures);
SST_CVAR(bool, title_movie_cover, true, "Phones: the title screen's movie (the clouds) covers the whole screen - scaled up evenly, cropped above and below - instead of fitting the 16:9 frame between black bars");
SST_CVAR(bool, racket_shadows, true, "Below SHADOWS HIGH (court shadows off): the players' rackets (the unskinned parts of the characters' own model files) still cast shadows, as the characters do");
SST_CVAR(bool, ui_fit_tall, sst::menu::video::kPhone, "Screens narrower than 16:9 (16:10 tablets): the 2D layer and the movies keep their proportions (fitted to the screen's width; bars on the top or bottom edge stay on it, full-screen backgrounds and fades still cover the screen) instead of being stretched 11% taller");
SST_CVAR(bool, main_menu_movie_fill, true, "Phones: the movie behind the main menu reaches the screen's right edge (stretched across, its left edge kept on the swoosh's curve) instead of ending at the 16:9 frame's edge");

namespace sst::native
{
  using namespace renderer_detail;

  // Record a guest draw; each stage fills DrawContext or reports a skipped draw
  void Renderer::Draw(const uint8_t *base, const DrawCall &call)
  {
    FlushDeferredFrontResolve("a draw");

    // End direct scene sampling before drawing into its target
    if (scene_direct_.valid && PlausibleAddress(call.device) && be32(base, call.device + kDevRT0) == scene_direct_.surface)
      EndSceneDirect("a draw into its target", SceneEnd::kAuto);

    draw_free_serial_ = call.free_serial ? call.free_serial : sst::heap::FreeSerial();
    ++stats_.draws;
    ++draw_seq_;
    ++stats_.prims[call.prim];

    if (!call.count)
      return;

    DrawContext d(base, call, prof_);

    if (RunMemexportDraw(d))
      return; // Morph pass: no rendering

    // FPS LIMIT 30: skip rendering, but keep memexport output
    if (skip_frame_)
      return;

    if (!SelectRenderTarget(d) || !ChooseTopology(d) || !ResolvePixelShader(d) || !DebugFilterDraw(d))
      return;

    if (!BuildVertexLayout(d) || !BindDrawTargets(d) || !SelectShaderVariants(d) || !BuildPipelineKey(d))
      return;

    if (!ReadIndices(d))
      return;

    if (d.rigid_probe)
      RigidSkinned(d, true);

    // SHADOWS MEDIUM: skip rigid trees, retain NPC shadows on OutRun / Monkey Ball
    if (d.rigid_check && RigidSkinned(d))
    {
      ++stats_.shadow_left_out;
      ++stats_.shadow_rigid_left;
      PublishLeftOut(d, true);
      return;
    }

    if (!GetDrawPipeline(d) || !ResolveVertexStreams(d) || !UploadVertices(d) || !UploadIndices(d))
      return;

    if (!SetConstantsAndViewport(d))
      return;

    RecordDraw(d);
    FringeDepthPass(d);
    DebugAfterDraw(d);
  }

  // Publish skipped shadow draws so the game thread can skip capture (shadow_skip.h)
  void Renderer::PublishLeftOut(DrawContext &d, bool skinned)
  {
    const DrawCall &call = d.call;

    if (!call.indexed || call.up_data || call.immediate || !shadow_skip::Enabled())
      return;

    const uint8_t *base = d.base;
    const uint32_t dev = d.dev;
    shadow_skip::PublishDraw(shadow_skip::DrawKey(be32(base, dev + kDevRT0), be32(base, dev + kDevDepth), be32(base, dev + kDevIndices), be32(base, dev + kDevVS), call.prim, call.base_vertex, call.start, call.count,
                                                  shadow_skip::Generation()),
                             skinned || Skinned(d.vs_entry)); // Use shader skinning; keep OutRun's crowd from being skipped whole
  }

  // Write depth only for blended fringes with alpha >= 0.5 to prevent fading from later draws
  void Renderer::FringeDepthPass(DrawContext &d)
  {
    const PipelineKey &key = d.key;

    if (!d.rt_mode || !d.depth_rt || !d.ps || !d.vs_entry || !d.shared_cpu || !scene_surfaces_.count(d.rt0))
      return;

    const uint64_t vs_hash = d.vs_entry->hash;

    if (key.depth_write && key.color_mask)
    {
      if (uint64_t &seen = solid_seen_[vs_hash & 255]; seen != vs_hash || !vs_hash)
      {
        solid_vs_.insert(vs_hash);
        seen = vs_hash;
      }

      return;
    }

    const bool alpha_test = ((d.colorcontrol >> 3) & 1) && (d.colorcontrol & 7) == 6; // GEQUAL
    const bool alpha_blend = (key.blend & 0xFFFF) == 0x0706;                          // src alpha, inv src alpha

    if (!sst::cvars::native_fringe_depth.Get() || !key.depth_enable || key.depth_write || !key.color_mask || !alpha_test || !alpha_blend || !solid_vs_.count(vs_hash))
      return;

    PipelineKey depth_key = key;
    depth_key.color_mask = 0;
    depth_key.depth_write = 1;
    gfx::Pipeline *pso = GetPipeline(depth_key, d.layout, d.vs, d.ps, false);

    if (!pso)
      return; // Pipeline still compiling

    const Upload shared = Allocate(512);

    if (!shared.cpu)
      return;

    std::memcpy(shared.cpu, d.shared_cpu, 80 * 4);
    const float ref = 0.5f;
    std::memcpy(shared.cpu + 68 * 4, &ref, 4);

    if (LogOnce(0xB800000000000000ull ^ (d.ps_entry ? d.ps_entry->hash & 0x00FFFFFFFFFFFFFFull : 0)))
      REXLOG_INFO("[sst-native] fringe depth: vs {:016X} ps {:016X} (blended model part) also writes depth where alpha >= 0.5", vs_hash, d.ps_entry ? d.ps_entry->hash : 0);

    list_->SetPipeline(*pso);
    list_->SetDrawConstants(d.vsc_gpu, d.psc_gpu, shared.gpu);
    NoteDraw(vs_hash, d.ps_entry ? d.ps_entry->hash : 0);

    if (d.draw_indexed)
      list_->DrawIndexed(d.draw_count, 0, d.convert || d.rect_list ? 0 : -int32_t(d.vmin));
    else
      list_->Draw(d.draw_count, 0);

    ++stats_.fringe_depth;
  }

  // Classify skinned characters / NPCs; exclude court data on OutRun and Monkey Ball
  bool Renderer::CharacterDraw(const DrawContext &d) const
  {
    if (!Skinned(d.vs_entry))
      return false;

    if (!sst::court::SkinnedScenery())
      return true;

    const uint32_t phys = FirstStreamPhys(d);
    return !(phys && sst::court::HaveCourtData() && sst::court::InCourtData(phys));
  }

  bool Renderer::PlayerDraw(const DrawContext &d) const
  {
    if (!Skinned(d.vs_entry))
      return false;

    const uint32_t phys = FirstStreamPhys(d);
    return !(phys && sst::court::HaveCourtData() && sst::court::InCourtData(phys));
  }

  // Cache rigid tree detection by range: fewer than 6 bones, all below 6, or VS F5776D8B98F89D43
  bool Renderer::RigidSkinned(DrawContext &d, bool probe)
  {
    constexpr uint32_t kTreeBones = 6;
    constexpr uint64_t kTreeVs = 0xF5776D8B98F89D43ull;

    if (!probe && d.vs_entry && d.vs_entry->hash == kTreeVs)
      return true;

    for (const DrawContext::HostElement &h : d.host_elements)
    {
      if (h.usage != 2 || h.stream < 0 || h.stream >= int(d.fetch_stream_count))
        continue;

      const auto &s = d.fetch_streams[h.stream];
      const uint32_t size = std::clamp(DeclFormatSize(h.fetch.format), 1u, 4u);
      const uint32_t phys = be32(d.base, d.dev + kDevFetchConstants + 8 * s.slot) & 0x1FFFFFFCu;

      if (!phys || !s.stride || d.vmax < d.vmin)
        return false;

      const uint64_t key = (uint64_t(phys + d.vmin * s.stride) << 20) ^ uint64_t(d.vmax - d.vmin) ^ (uint64_t(h.fetch.offset) << 56);

      if (const auto it = rigid_cache_.find(key); !probe && it != rigid_cache_.end())
        return it->second;

      const uint32_t count = d.vmax - d.vmin + 1, samples = std::min(count, 256u);
      // Fetch addresses use physical_membase_, not base
      if (!GuestPhysicalReadable(phys + d.vmin * s.stride, count * s.stride))
        return false;

      const uint8_t *first = physical_membase_ + phys + d.vmin * s.stride + h.fetch.offset;
      std::bitset<256> bones;
      uint32_t highest = 0;

      for (uint32_t i = 0; i < samples; ++i)
      {
        const uint32_t v = d.vmin + (samples > 1 ? uint32_t(uint64_t(i) * (count - 1) / (samples - 1)) : 0);
        const uint8_t *p = physical_membase_ + phys + v * s.stride + h.fetch.offset;

        for (uint32_t k = 0; k < size; ++k)
        {
          bones.set(p[k]);
          highest = std::max<uint32_t>(highest, p[k]);
        }
      }

      const uint32_t named = uint32_t(bones.count());
      const bool tree = named < kTreeBones && highest < kTreeBones;
      const uint8_t *b = first;

      if (probe)
      {
        REXLOG_INFO("[sst-native] OutRun / Monkey Ball court: a player's draw at {:08X} ({} vertices; blend indices format {} offset {} stride {}, first {:02X}{:02X}{:02X}{:02X}): {} bones, highest {}{}", phys + d.vmin * s.stride, count, h.fetch.format, h.fetch.offset, s.stride, b[0], b[1], b[2], b[3], named, highest, tree ? " - would pass for a tree" : "");
        return tree;
      }

      if (rigid_cache_.size() > 8192)
        rigid_cache_.clear();

      rigid_cache_.emplace(key, tree);

      if (rigid_logged_ < 64)
      {
        ++rigid_logged_;
        REXLOG_INFO("[sst-native] OutRun / Monkey Ball court ({}), SHADOWS MEDIUM: skinned caster at {:08X} (vs {:016X}, {} vertices; blend indices format {} offset {} stride {}, first {:02X}{:02X}{:02X}{:02X}): {} bones, highest {} - {}", sst::court::IsOutRun() ? "OutRun" : "Monkey Ball", phys + d.vmin * s.stride, d.vs_entry ? d.vs_entry->hash : 0, count, h.fetch.format, h.fetch.offset, s.stride, b[0], b[1], b[2], b[3], named, highest, tree ? "a tree's piece, no shadow" : "an NPC, casts");
      }

      return tree;
    }

    return false;
  }

  bool Renderer::OutsideCourtData(const DrawContext &d) const
  {
    const uint32_t phys = FirstStreamPhys(d);
    return phys && sst::court::HaveCourtData() && !sst::court::InCourtData(phys);
  }

  bool Renderer::CharacterModelDraw(const DrawContext &d)
  {
    const uint32_t file = ModelFileId(FirstStreamPhys(d));
    return file && file < model_names_.size() && model_names_[file].rfind("characters\\", 0) == 0;
  }

  // Log mission casters by 64 KB vertex page
  void Renderer::LogMissionCaster(const DrawContext &d)
  {
    const uint32_t phys = FirstStreamPhys(d);

    if (mission_caster_logged_.size() >= 24 || !mission_caster_logged_.insert(phys >> 16).second)
      return;

    REXLOG_INFO("[sst-native] shadow caster kept as a mission object: vs {:016X}, vertices at {:08X} (not court data)", d.vs_entry ? d.vs_entry->hash : 0, phys);
  }

  // Map a guest physical address to its .gog file ID (0: none)
  uint32_t Renderer::ModelFileId(uint32_t phys)
  {
    if (const uint32_t loads = sst::court::GpuFileLoads(); loads != model_file_loads_)
    {
      model_file_loads_ = loads;
      model_page_ids_.clear();
    }

    if (model_names_.empty())
    {
      model_names_.emplace_back("(no .gog: dynamic / immediate vertices)");
      model_ids_.emplace(model_names_.back(), 0);
    }

    if (!phys)
      return 0;

    if (const auto it = model_page_ids_.find(phys >> 16); it != model_page_ids_.end())
      return it->second;

    // Cache only uniform 64 KB pages to avoid misidentifying neighboring allocations
    bool uniform = false;
    std::string name = sst::court::GpuFileAt(phys, &uniform);
    uint32_t id = 0;

    // Group unknown model data by 16 MB physical range
    if (name.empty())
      name = std::format("(not a known .gog: physical {:02X}xxxxxx)", phys >> 24);

    if (!name.empty())
    {
      const auto [it, added] = model_ids_.emplace(name, uint32_t(model_names_.size()));

      if (added)
        model_names_.push_back(std::move(name));

      id = it->second;
    }

    if (uniform)
      model_page_ids_.emplace(phys >> 16, id);

    return id;
  }

  uint32_t Renderer::FirstStreamPhys(const DrawContext &d) const
  {
    if (d.call.up_data || !d.fetch_stream_count)
      return 0;

    return be32(d.base, d.dev + kDevFetchConstants + 8 * d.fetch_streams[0].slot) & 0x1FFFFFFCu;
  }

  // Log each caster shader's character / court classification once
  void Renderer::LogShadowCaster(const DrawContext &d, bool skinned)
  {
    if (!d.vs_entry || caster_logged_.size() >= 96 || !caster_logged_.insert(d.vs_entry->hash).second)
      return;

    std::string usages;

    for (const auto &in : d.vs_entry->vertex_inputs)
      usages += std::format("{}{}", usages.empty() ? "" : ",", in.usage);

    const uint32_t phys = FirstStreamPhys(d);
    REXLOG_INFO("[sst-native] shadow caster vs {:016X}: input usages {} ({}), vertices at {:08X} ({}): {}", d.vs_entry->hash, usages, skinned ? "blend weights" : "no blend weights", phys,
                !sst::court::HaveCourtData() ? "court data not found" : sst::court::InCourtData(phys) ? "court data"
                                                                                                      : "not court data",
                skinned ? "character / NPC" : "court");
  }

  // Resolve the vertex shader and run morph passes regardless of target; no rendering
  bool Renderer::RunMemexportDraw(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    const uint32_t dev = d.dev;
    PhaseClock &clk = d.clk;
    const uint32_t vs_obj = be32(base, dev + kDevVS), ps_obj = be32(base, dev + kDevPS);
    clk.Switch(kPhShaders);
    ShaderEntry *vs_entry = ResolveShader(base, vs_obj, true);
    clk.Switch(kPhOther);

    if (rt_trace_.active)
      TraceDraw(base, dev, call, vs_entry && vs_entry->memexport);

    if (vs_entry && vs_entry->memexport)
    {
      PublishConstantUse(guest_watch::ShaderKey(vs_obj, be32(base, vs_obj + 0x20)), 0xFFFF); // Scan c0-c255 for stream constants
      clk.Switch(kPhMemexport);
      RunMemexport(base, call, vs_obj, vs_entry);
      return true;
    }

    d.vs_obj = vs_obj;
    d.ps_obj = ps_obj;
    d.vs_entry = vs_entry;
    return false;
  }

  // Skip unsupported color targets in legacy mode
  bool Renderer::SelectRenderTarget(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const uint32_t dev = d.dev;

    // Render target
    const uint32_t rt0 = be32(base, dev + kDevRT0);

    if (!rt0)
    {
      ++stats_.skip_rt;
      return false;
    }

    const uint32_t rt_size = be32(base, rt0 + 0x24);
    ++stats_.render_targets[(uint64_t(rt0) << 32) | rt_size];

    if (LogOnce(0x9000000000000000ull | rt0))
    {
      REXLOG_INFO("[sst-native] render target {:08X}: size word {:08X} (~{}x{}), depth {:08X}, viewport scale {} {} {} offset {} {} {}, VTE {:08X}",
                  rt0, rt_size, (rt_size >> 18) + 1, ((rt_size >> 3) & 0x7FFF) + 1, be32(base, dev + kDevDepth), RegF(base, dev, PA_CL_VPORT_XSCALE), RegF(base, dev, PA_CL_VPORT_YSCALE), RegF(base, dev, PA_CL_VPORT_ZSCALE), RegF(base, dev, PA_CL_VPORT_XOFFSET), RegF(base, dev, PA_CL_VPORT_YOFFSET), RegF(base, dev, PA_CL_VPORT_ZOFFSET), Reg(base, dev, PA_CL_VTE_CNTL));
    }

    const bool rt_mode = RenderTargetsEnabled();
    const bool rt_selected = rt_mode || RenderTargetSelected(base, dev, rt_size);

    if (sst::cvars::native_rt.Get() == "auto")
      (rt_selected ? main_rts_ : other_rts_).insert(rt0);

    if (!rt_selected)
    {
      ++stats_.skip_rt;
      return false;
    }

    d.rt0 = rt0;
    d.rt_mode = rt_mode;
    return true;
  }

  bool Renderer::ChooseTopology(DrawContext &d)
  {
    const DrawCall &call = d.call;
    const bool rt_mode = d.rt_mode;
    D3D_PRIMITIVE_TOPOLOGY &topology = d.topology;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE &topology_type = d.topology_type;
    bool &rect_list = d.rect_list;
    bool &convert = d.convert; // TRIFAN / QUADLIST -> indexed triangle list

    switch (call.prim)
    {
    case 1:
      topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
      break;

    case 2:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
      break;

    case 3:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
      break;

    case 4:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      break;

    case 6:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      break;

    case 5: // TRIFAN

    case 0xD: // QUADLIST
      if (!sst::cvars::native_quads.Get())
      {
        ++stats_.skip_prim;
        return false;
      }

      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      convert = true;
      break;

    case 8: // RECTLIST: add the fourth corner on the CPU
      if (!rt_mode)
      {
        ++stats_.skip_prim;
        return false;
      }

      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      rect_list = true;
      break;

    default: // Unsupported topology
      ++stats_.skip_prim;
      return false;
    }

    return true;
  }

  // Rebuild shaders missed by Create*Shader hooks from their container and microcode
  bool Renderer::ResolvePixelShader(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    const uint32_t vs_obj = d.vs_obj, ps_obj = d.ps_obj;
    const ShaderEntry *vs_entry = d.vs_entry;
    ShaderEntry *&ps_entry = d.ps_entry;
    PhaseClock &clk = d.clk;
    clk.Switch(kPhShaders);
    ps_entry = ps_obj ? ResolveShader(base, ps_obj, false) : nullptr;
    clk.Switch(kPhOther);

    if (!vs_entry || vs_entry->memexport || (ps_obj && !ps_entry))
    {
      ++stats_.skip_shader;

      if (stats_.skip_shader_logged++ < 8)
      {
        REXLOG_INFO("[sst-native] skipped draw: VS {:08X} ({}) PS {:08X} ({}) prim {} count {}", vs_obj, !vs_entry ? "unknown" : vs_entry->memexport ? "memexport"
                                                                                                                                                     : "ok",
                    ps_obj, !ps_obj ? "none" : ps_entry ? "ok"
                                                        : "unknown",
                    call.prim, call.count);
      }

      return false;
    }

    return true;
  }

  // Read render state and bind host color / depth targets
  bool Renderer::BindDrawTargets(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const uint32_t dev = d.dev;
    const uint32_t rt0 = d.rt0;
    const bool rt_mode = d.rt_mode;
    HostRT *&color_rt = d.color_rt;
    HostRT *&depth_rt = d.depth_rt;
    uint32_t &target_w = d.target_w, &target_h = d.target_h;
    d.depthcontrol = Reg(base, dev, RB_DEPTHCONTROL);
    d.colorcontrol = Reg(base, dev, RB_COLORCONTROL);
    d.mode = Reg(base, dev, PA_SU_SC_MODE_CNTL);
    const uint32_t depthcontrol = d.depthcontrol;
    target_w = width_;
    target_h = height_;

    if (rt_mode)
    {
      // Viewport extent for oversized targets
      uint32_t vw = 0, vh = 0;

      if (Reg(base, dev, PA_CL_VTE_CNTL) & 1)
      {
        const float xs = std::fabs(RegF(base, dev, PA_CL_VPORT_XSCALE));
        const float ys = std::fabs(RegF(base, dev, PA_CL_VPORT_YSCALE));
        const float xo = RegF(base, dev, PA_CL_VPORT_XOFFSET), yo = RegF(base, dev, PA_CL_VPORT_YOFFSET);

        if (std::isfinite(xs + ys + xo + yo) && xs < 8192 && ys < 8192)
        {
          vw = uint32_t(std::max(0.0f, std::ceil(xo + xs)));
          vh = uint32_t(std::max(0.0f, std::ceil(yo + ys)));
        }
      }

      const uint32_t ds_surface = be32(base, dev + kDevDepth);
      const Scale2 rs = SurfaceScale(base, dev, rt0, ds_surface);

      if (rs == shadow_scale_ && (shadow_surfaces_.count(rt0) || shadow_surfaces_.count(ds_surface)))
      {
        shadow_skip::NoteShadowTarget(rt0, ds_surface); // Disable view culling for skinned casters

        if (shadows_off_)
        {
          ++stats_.skip_cull; // SHADOWS OFF: skip shadow map draws
          return false;
        }

        // CHAR SHADOWS: skinned casters; COURT SHADOWS: scenery
        const bool skinned = CharacterDraw(d);
        ++(skinned ? stats_.shadow_char_draws : stats_.shadow_court_draws);

        // Reset tree cache and logs when court data changes
        if (const uint32_t loads = sst::court::CourtLoads(); loads != rigid_court_)
        {
          rigid_court_ = loads;
          rigid_cache_.clear();
          rigid_logged_ = rigid_probes_ = 0;
        }

        if (skinned && sst::court::SkinnedScenery() && rigid_probes_ < 6)
        {
          ++rigid_probes_;
          d.rigid_probe = true;
        }
        LogShadowCaster(d, skinned);

        // Keep non-court mission objects at LOW / MEDIUM; keep all Planet Map casters
        const bool mission_object = !skinned && court_shadows_off_ && ((sst::game::MissionMode() && OutsideCourtData(d)) || sst::game::PlanetMap());

        if (mission_object)
        {
          ++stats_.shadow_mission_objects;
          LogMissionCaster(d);
        }
        // SHADOWS MEDIUM: defer OutRun / Monkey Ball tree checks until vertices are known
        else if (!skinned && court_shadows_off_ && !npc_shadows_off_ && Skinned(d.vs_entry) && sst::court::SkinnedScenery())
        {
          d.rigid_check = true;
        }
        // SHADOWS LOW: keep players / COM and their unskinned rackets
        else if (!skinned && court_shadows_off_ && !char_shadows_off_ && sst::cvars::racket_shadows.Get() && CharacterModelDraw(d))
        {
          ++stats_.shadow_rackets;
        }
        else if (skinned ? char_shadows_off_ || (npc_shadows_off_ && !PlayerDraw(d)) : court_shadows_off_)
        {
          ++stats_.shadow_left_out;
          PublishLeftOut(d, skinned);
          return false;
        }
      }

      const uint32_t samples = (scene_surfaces_.count(rt0) || scene_surfaces_.count(ds_surface)) ? msaa_ : 1;
      color_rt = GetHostRT(base, rt0, false, rs, samples, vw, vh);

      if (!color_rt)
      {
        ++stats_.skip_rt;
        return false;
      }

      if (bloom_off_ && BloomSurface(*color_rt, rt0))
      {
        ++stats_.skip_cull; // BLOOM OFF: keep glow targets black
        return false;
      }

      const uint32_t ds = be32(base, dev + kDevDepth);

      // After Burner shimmer (320x240, VS 173995C36B9236CB): use scene depth for sprites (GREATER, no writes)
      if (ds && !(depthcontrol & 3) && d.call.immediate && sst::cvars::native_shimmer_occlusion.Get() && ShimmerSurface(*color_rt, rt0))
      {
        HostRT *shimmer_depth = GetHostRT(base, ds, true, rs, samples, vw, vh);

        if (shimmer_depth && shimmer_depth->glow_filled == submitted_ && shimmer_depth->width == color_rt->width && shimmer_depth->height == color_rt->height &&
            shimmer_depth->samples == color_rt->samples)
        {
          d.depthcontrol = (depthcontrol & ~0x76u) | 0x2u | (4u << 4);
          depth_rt = shimmer_depth;
          ++stats_.shimmer_occluded;
        }
      }

      if (ds && (depthcontrol & 3)) // Stencil or depth test enabled
      {
        depth_rt = GetHostRT(base, ds, true, rs, samples, vw, vh);

        if (depth_rt && (depth_rt->width != color_rt->width || depth_rt->height != color_rt->height || depth_rt->samples != color_rt->samples))
        {
          if (LogOnce(0xAC00000000000000ull ^ (uint64_t(rt0) << 24) ^ ds))
            REXLOG_INFO("[sst-native] colour target {:08X} ({}x{}) and depth {:08X} ({}x{}) differ in size: drawing without depth", rt0, color_rt->width, color_rt->height, ds, depth_rt->width, depth_rt->height);

          depth_rt = nullptr;
        }

        // Glow occlusion: only immediate-mode draws use scene depth; other sprites test in shaders
        if (depth_rt && depth_rt->glow_filled == submitted_ && !d.call.immediate)
          depth_rt = nullptr;
      }

      target_w = color_rt->width;
      target_h = color_rt->height;
    }

    d.has_depth = rt_mode ? depth_rt != nullptr : be32(base, dev + kDevDepth) != 0;
    d.draw_scale = color_rt ? color_rt->scale : output_scale_[target_];
    return true;
  }

  bool Renderer::ReflectionsOn()
  {
    return sst::cvars::reflections.Get() != 0;
  }

  // Reflections OFF: whether this draw's material goes without its highlights and reflections
  bool Renderer::FlatMaterial(const DrawContext &d)
  {
    const uint32_t mask = d.ps_entry ? d.ps_entry->spec_mask.load(std::memory_order_relaxed) : 0;

    if (ReflectionsOn() || !(mask & sst::xenos::kSpecFlat))
      return false;

    // Preserve Eggman's glasses reflections, identified by their 648 indices (we're preserving because his goggles look lifeless without them; the PS2/Wii games had a baked gloss texture for them instead since those SD versions already had reflections off)
    constexpr uint32_t kEggmanGlasses = 648;
    return !((mask & sst::xenos::kSpecSoft) && d.call.count == kEggmanGlasses && FromModelFile(d, "characters\\eggman\\"));
  }

  bool Renderer::FromModelFile(const DrawContext &d, const char *prefix)
  {
    if (d.call.up_data)
      return false;

    for (uint32_t i = 0; i < d.fetch_stream_count; ++i)
    {
      const uint32_t file = ModelFileId(be32(d.base, d.dev + kDevFetchConstants + 8 * d.fetch_streams[i].slot) & 0x1FFFFFFCu);

      if (file && file < model_names_.size() && model_names_[file].starts_with(prefix))
        return true;
    }

    return false;
  }

  // Cull empty draws and request shader variants; skip pending compiles, prioritize urgent ones
  bool Renderer::SelectShaderVariants(DrawContext &d)
  {
    const uint32_t colorcontrol = d.colorcontrol, mode = d.mode;
    const ShaderEntry *ps_entry = d.ps_entry;
    uint32_t ps_spec = 0;
    const bool alpha_test = (colorcontrol >> 3) & 1;
    const uint32_t alpha_func = colorcontrol & 7;

    if (alpha_test && alpha_func == 0) // NEVER
    {
      ++stats_.skip_cull;
      return false;
    }

    if (alpha_test && alpha_func != 7)
      ps_spec |= sst::xenos::kSpecAlphaTest;

    if ((mode & 3) == 3) // both faces culled
    {
      ++stats_.skip_cull;
      return false;
    }

    d.flat = FlatMaterial(d);
    stats_.flat_draws += d.flat;

    if (d.flat && shaders_->spirv())
      ps_spec |= sst::xenos::kSpecFlat;

    d.vs = shaders_->GetVariant(d.vs_entry, d.vs_spec, true);
    d.ps = ps_entry ? shaders_->GetVariant(d.ps_entry, ps_spec, true) : nullptr;
    d.debug_shading = sst::cvars::native_debug_shading.Get() && debug_ps_;

    if (!d.vs || (ps_entry && !d.ps))
    {
      ++stats_.skip_pending;
      return false;
    }

    d.bisect_hide = DebugBisectHides(d);
    return true;
  }

  // Build pipeline key from shaders, layout, render state and target formats
  bool Renderer::BuildPipelineKey(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const uint32_t dev = d.dev;
    const uint32_t depthcontrol = d.depthcontrol, colorcontrol = d.colorcontrol, mode = d.mode;
    const bool rt_mode = d.rt_mode, has_depth = d.has_depth, rect_list = d.rect_list, bisect_hide = d.bisect_hide;
    const HostRT *color_rt = d.color_rt, *depth_rt = d.depth_rt;
    const ShaderVariant *vs = d.vs;
    const ShaderVariant *&ps = d.ps;
    const bool debug_shading = d.debug_shading;
    const D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type = d.topology_type;
    const uint64_t *layout_hash_input = d.layout_hash_input;
    const uint32_t layout_words = d.layout_words;
    PipelineKey &key = d.key;
    std::memset(&key, 0, sizeof(key));

    if (debug_shading && ps)
      ps = debug_ps_.get();

    key.vs = vs;
    key.ps = ps;
    key.layout_hash = XXH3_64bits(layout_hash_input, layout_words * sizeof(uint64_t));
    key.blend = Reg(base, dev, RB_BLENDCONTROL0);

    if (sst::cvars::native_skip_blended.Get() && ps && (key.blend & 0xFFFF) != 0x0001 && (Reg(base, dev, RB_COLOR_MASK) & 0xF))
    {
      ++stats_.skip_cull;
      return false;
    }

    key.color_mask = ps && !bisect_hide ? uint8_t(Reg(base, dev, RB_COLOR_MASK) & 0xF) : 0;

    if (LogOnce(0xD000000000000000ull | (uint64_t(key.color_mask) << 32) | key.blend))
      REXLOG_INFO("[sst-native] new state: colour mask {:X} blend {:08X} depth {:08X} colour control {:08X} mode {:08X}", key.color_mask, key.blend, depthcontrol, colorcontrol, mode);

    key.depth_enable = has_depth && ((depthcontrol >> 1) & 1);
    key.depth_write = key.depth_enable && ((depthcontrol >> 2) & 1);
    key.depth_func = key.depth_enable ? uint8_t((depthcontrol >> 4) & 7) : 7;
    key.cull = rect_list ? 0 : uint8_t(mode & 3);
    key.rtv_format = rt_mode ? uint8_t(color_rt->format) : 0;
    key.dsv = rt_mode ? (depth_rt ? 2 : 1) : 0;

    // MSAA: log2(samples) in bits 4-7; 0 without MSAA
    if (rt_mode && color_rt->samples > 1)
      key.dsv |= uint8_t(std::countr_zero(color_rt->samples) << 4);

    key.front_ccw = ((mode >> 2) & 1) ? 0 : 1;

    // Polygon bias: mode bits 11-13; dev+0x2A50..+0x2A5C. Scale in 1/16 subpixels, offset in float24 depth ULPs
    if (key.depth_enable && (mode & (7u << 11)))
    {
      const bool front = (mode >> 11) & 1, para = (mode >> 13) & 1;
      const uint32_t at = dev + ((front || para) ? 0x2A50 : 0x2A58);
      float scale, offset;
      const uint32_t sv = be32(base, at), ov = be32(base, at + 4);
      std::memcpy(&scale, &sv, 4);
      std::memcpy(&offset, &ov, 4);

      if (std::isfinite(scale) && std::isfinite(offset))
      {
        int32_t bias = int32_t(std::ceil(std::fabs(offset) * float(1u << 21))) << 3;
        key.depth_bias = offset < 0 ? -bias : bias;
        key.slope_bias = scale * (1.0f / 16.0f);

        if (LogOnce(0xAE00000000000000ull ^ (uint64_t(sv) << 20) ^ ov))
          REXLOG_INFO("[sst-native] polygon offset: scale {} offset {} (mode {:08X}) -> depth bias {} slope {}", scale, offset, mode, key.depth_bias, key.slope_bias);
      }
    }

    // COURT SHADOWS OFF: darken opaque court draws via blend constant after depth / target setup
    d.court_dark = false;

    // Darken shadow-map users except OutRun, where lighting was uneven
    if (court_shadows_off_ && !sst::court::IsOutRun() && d.rt_mode && (key.blend & 0x1FFF1FFF) == 0x00010001 && sst::cvars::court_shadowless_light.Get() < 100 &&
        scene_surfaces_.count(be32(base, dev + kDevRT0)) && !Skinned(d.vs_entry) && ps && SamplesVolume(d.ps_entry))
    {
      key.blend = (key.blend & ~0x1FFFu) | 0x000Cu; // RGB = constant * source; alpha unchanged
      d.court_dark = true;
      ++stats_.court_darkened;
    }

    key.topology_type = uint8_t(topology_type);
    return true;
  }

  // Skip pending pipelines; compile UI-like draws immediately
  bool Renderer::GetDrawPipeline(DrawContext &d)
  {
    d.clk.Switch(kPhPipeline);
    const bool ui_like = (!d.key.depth_enable || d.key.depth_func == 7) && d.vmax >= d.vmin && d.vmax - d.vmin < 256; // No depth test or ALWAYS
    d.pso = GetPipeline(d.key, d.layout, d.vs, d.ps, ui_like);

    if (!d.pso)
    {
      ++stats_.skip_pipeline;
      return false;
    }

    if (!recording_)
      BeginFrame();

    return true;
  }

  // Fit UI to a centered 16:9 box and anchor edge-touching layers
  Renderer::UiFit Renderer::FitUi(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    const uint32_t dev = d.dev;
    const ShaderEntry *vs_entry = d.vs_entry;
    const uint32_t vs_obj = d.vs_obj, rt0 = d.rt0, depthcontrol = d.depthcontrol;
    const HostRT *color_rt = d.color_rt;
    const uint32_t first_vertex = d.first_vertex, vertex_count = d.vertex_count;

    // Keep 2D UI proportions (w = 1); for unmeasured UI not sampling full-screen copies:
    // - Full-width quads stretch.
    // - Edge-touching layers anchor to the screen edge.
    // - Clip fitted 2D in the scene target to the 16:9 box.
    bool ui_fit = false, box_clip = false;
    float edge_a = 0.0f, edge_b = 0.0f;   // Edge transform: x' = a x + b (0 if unused)
    float edge_ay = 0.0f, edge_by = 0.0f; // (taller than 16:9) y' = a y + b (0 if unused)
    uint32_t loose = 0;                   // quads that keep out of it
    bool right_side = false;              // (measured: flat, from inside the left edge to the right edge)

    if ((ui_fit_x_ != 1.0f || ui_fit_y_ != 1.0f) && sst::cvars::native_ui_fit.Get() && color_rt && !color_rt->depth && color_rt->width * 10 >= width_ * 9 && !shadow_surfaces_.count(rt0))
    {
      // Skip depth-writing 3D measurements except small draws (e.g. loading sprites)
      const bool depth_test = (depthcontrol & 6) == 6; // Z_ENABLE + Z_WRITE_ENABLE

      // Skip measuring depth-tested scene draws larger than a quad
      const bool scene_3d = sst::cvars::native_ui_fit_skip_3d.Get() && (depthcontrol & 2) && vertex_count > 6 && scene_surfaces_.count(rt0);
      const bool measure = (!depth_test || vertex_count <= 6) && !scene_3d;
      // Hash each vertex stream's drawn range for MeasureDraw's cache
      uint64_t data_hash = 0;

      if (measure && !call.up_data && vertex_count && d.fetch_stream_count && sst::cvars::native_ui_fit_cache.Get())
      {
        uint64_t parts[kMaxStreams] = {};
        bool ok = true;

        for (uint32_t i = 0; i < d.fetch_stream_count && ok; ++i)
        {
          const auto &rs = d.resolved[i];
          const size_t stride = d.fetch_streams[i].stride, begin = size_t(first_vertex) * stride, bytes = size_t(vertex_count) * stride;
          ok = rs.src && begin + bytes <= rs.size;

          if (ok)
            parts[i] = XXH3_64bits(rs.src + begin, bytes) ^ (uint64_t(rs.endian) << 60);
        }

        if (ok)
          data_hash = XXH3_64bits(parts, sizeof(uint64_t) * d.fetch_stream_count) | 1;
      }

      // Cache projected-only shader / target verdicts; recheck every 32 draws for flat UI
      const bool verdict = measure && vs_entry && sst::cvars::native_ui_fit_3d_verdict.Get();
      const uint64_t verdict_key = verdict ? vs_entry->hash ^ (uint64_t(rt0) * 0x9E3779B97F4A7C15ull) : 0;
      Verdict3d *known = nullptr;

      if (verdict)
      {
        if (ui_verdicts_.size() > 4096)
          ui_verdicts_.clear();

        known = &ui_verdicts_[verdict_key];
      }

      DrawExtent ext{};

      if (known && !known->flat_seen && known->projected >= kVerdictDraws && (++known->skipped & 31) != 0)
      {
        ext = {true, false, 0, 0, 0, 0};
        ++stats_.measured_known_3d;
      }
      else if (measure)
      {
        ext = MeasureDraw(base, call, vs_obj, vs_entry, first_vertex, vertex_count, data_hash);
        right_side = ext.ok && ext.flat && ext.x0 > -0.98f && ext.x1 >= 0.98f;

        if (known && ext.ok)
        {
          if (ext.flat)
            known->flat_seen = true;
          else
            known->projected = std::min<uint32_t>(known->projected + 1, kVerdictDraws);
        }
      }

      if (depth_test && scene_surfaces_.count(rt0) && vertex_count <= 6 && vs_entry && LogOnce(0xD100000000000000ull ^ vs_entry->hash ^ (uint64_t(ext.ok) << 40) ^ (uint64_t(ext.flat) << 41)))
        REXLOG_INFO("[sst-native] aspect: small depth-tested draw in the 3D target (vs {:016X}, {} vertices, {}, {}) - {}", vs_entry->hash, vertex_count, call.up_data ? "user memory" : "vertex buffer", ext.ok ? (ext.flat ? "flat" : "3D") : "not measured", ext.ok && ext.flat ? "fitted" : "not fitted");

      if (depth_test && !(ext.ok && ext.flat))
      {
        ui_fit = false;
      }
      else if (ext.ok)
      {
        const bool touch_l = ext.x0 >= -1.02f && ext.x0 <= -0.98f;
        const bool touch_r = ext.x1 >= 0.98f && ext.x1 <= 1.02f;

        // Fit quads already widened by menu/scene_widen.cpp
        const bool within = ext.x0 >= -1.05f && ext.x1 <= 1.05f;
        const bool full = (ext.x0 <= -0.98f && ext.x1 >= 0.98f && vertex_count <= 6 && within) || (touch_l && touch_r);
        ui_fit = ext.flat && !full;

        // Stretch single quads only to avoid breaking curved shapes
        if (ui_fit && ui_fit_x_ < 1.0f && (touch_l || touch_r) && vertex_count <= 6 && ext.x1 - ext.x0 >= 0.2f)
        {
          const float k = ui_fit_x_;

          if (touch_l)
          {
            edge_a = (ext.x1 * k + 1.0f) / (ext.x1 + 1.0f);
            edge_b = edge_a - 1.0f;
          }
          else
          {
            edge_a = (1.0f - ext.x0 * k) / (1.0f - ext.x0);
            edge_b = 1.0f - edge_a;
          }
        }

        // Fit flat UI layers to the 16:9 area on taller screens. Keep full-screen backgrounds stretched and edge-aligned layers anchored.
        if (ui_fit_y_ < 1.0f && ext.flat && !draw_movie_ && (full || ui_fit))
        {
          // Allow larger layers to extend slightly beyond the screen edges.
          const bool big = ext.y1 - ext.y0 >= 0.3f;
          const bool touch_b = ext.y0 <= -0.98f && (ext.y0 >= -1.02f || (big && ext.y0 >= -1.4f));
          const bool touch_t = ext.y1 >= 0.98f && (ext.y1 <= 1.02f || (big && ext.y1 <= 1.4f));

          if (!(full && touch_b && touch_t))
          {
            ui_fit = true;
            const float k = ui_fit_y_;

            // Extend simple edge-aligned layers while keeping their inner edges aligned with the UI.
            if ((touch_b || touch_t) && vertex_count <= 64 && ext.y1 - ext.y0 >= 0.02f)
            {
              if (touch_b && touch_t)
              {
                edge_ay = 1.0f; // Preserve full screen height
                edge_by = 0.0f;
              }
              else if (touch_b)
              {
                edge_ay = (ext.y1 * k + 1.0f) / (ext.y1 + 1.0f);
                edge_by = edge_ay - 1.0f;
              }
              else
              {
                edge_ay = (1.0f - ext.y0 * k) / (1.0f - ext.y0);
                edge_by = 1.0f - edge_ay;
              }

              if (d.convert && call.prim == 13 && !call.indexed)
                loose = ext.loose;
            }
          }
        }

        // Letterbox movies on taller screens, except title screen clouds.
        if (ui_fit_y_ < 1.0f && ext.flat && draw_movie_)
          ui_fit = true;
      }
      else
      {
        // Fit unmeasured UI draws; in scene targets, require user memory and no depth test
        const bool z_test = (depthcontrol & 2) != 0;
        ui_fit = !draw_composite_ && (!scene_surfaces_.count(rt0) || (call.up_data && !z_test));

        if (!scene_3d && scene_surfaces_.count(rt0) && vs_entry && vertex_count <= 64 && LogOnce(0xD000000000000000ull ^ vs_entry->hash ^ (uint64_t(z_test) << 40)))
          REXLOG_INFO("[sst-native] aspect: unmeasured draw in the 3D target (vs {:016X}, prim {}, {} vertices, {}, depth {:08X}) - {}", vs_entry->hash, call.prim, vertex_count, call.up_data ? "user memory" : "vertex buffer", depthcontrol, ui_fit ? "fitted" : "not fitted");
      }

      // F9 aspect-ratio capture
      if (capture_active_ && (ui_fit || (ext.ok && vertex_count <= 64)))
      {
        REXLOG_INFO("[sst-native] fit{}: draw {} rt {:08X}{} prim {} verts {} vs {:016X} depthctl {:08X} measured {} flat {} x {:.3f}..{:.3f} y {:.3f}..{:.3f} edge {:.3f} box {} composite {} viewport x {:.1f}+{:.1f} y {:.1f}+{:.1f} vte {:08X}{}",
                    ui_fit ? "" : " (NOT fitted)", draw_seq_, rt0, scene_surfaces_.count(rt0) ? " (scene)" : "", call.prim, vertex_count, vs_entry ? vs_entry->hash : 0, depthcontrol, ext.ok, ext.flat, ext.x0, ext.x1, ext.y0, ext.y1, edge_a, box_clip, draw_composite_, RegF(base, dev, PA_CL_VPORT_XOFFSET), RegF(base, dev, PA_CL_VPORT_XSCALE), RegF(base, dev, PA_CL_VPORT_YOFFSET), RegF(base, dev, PA_CL_VPORT_YSCALE), Reg(base, dev, PA_CL_VTE_CNTL), draw_textures_);
      }
    }

    // Phone menu movie: stretch to the right edge under the swoosh (x=0.45), or shift without scaling
    bool movie_fill = false, cover = false;

    // Phone title clouds fill the screen with vertical cropping; other movies keep their aspect
    if (ui_fit && draw_movie_ && edge_a == 0.0f && (ui_fit_x_ < 1.0f || ui_fit_y_ < 1.0f) && sst::menu::video::kPhone && sst::cvars::title_movie_cover.Get() && sst::input::TitleScreenUp() && sst::movie::CloudsPlaying())
    {
      cover = true;

      if (LogOnce(0xD200000000000002ull))
        REXLOG_INFO("[sst-native] title screen: the movie covers the screen (x{:.3f}, cropped {})", 1.0f / std::min(ui_fit_x_, ui_fit_y_), ui_fit_x_ < 1.0f ? "above and below" : "at the sides");
    }
    else if (ui_fit && draw_movie_ && edge_a == 0.0f && ui_fit_x_ < 1.0f && sst::menu::video::kPhone && sst::input::touch::OnMenus())
    {
      if (sst::cvars::main_menu_movie_fill.Get())
      {
        constexpr float kCurve = 2.0f * 0.45f - 1.0f; // Clip-space X
        const float dx = 2.0f * float(std::clamp(sst::cvars::main_menu_swoosh_dx.Get(), 0.0, 0.05));
        edge_a = (1.0f - ui_fit_x_ * (kCurve + dx + 0.01f)) / (1.0f - kCurve); // 0.01 overlap under the swoosh's white edge
        edge_b = 1.0f - edge_a;
        movie_fill = true;

        if (LogOnce(0xD200000000000001ull))
          REXLOG_INFO("[sst-native] menus: the movie stretched to the screen's right edge (x' = {:.4f} x + {:.4f}, fitted {:.4f})", edge_a, edge_b, ui_fit_x_);
      }
      else if (sst::cvars::main_menu_movie_right.Get())
      {
        edge_a = ui_fit_x_;
        edge_b = 1.0f - ui_fit_x_;

        if (LogOnce(0xD200000000000000ull))
          REXLOG_INFO("[sst-native] menus: the movie moved to the screen's right edge ({:.3f})", edge_b);
      }
    }

    // Scale menu movies to fill taller screens, keeping right-side movies anchored and full-width movies centered.
    if (ui_fit && draw_movie_ && !cover && edge_a == 0.0f && ui_fit_y_ < 1.0f && ui_fit_x_ >= 1.0f && sst::menu::video::kPhone && sst::cvars::main_menu_movie_fill.Get() && sst::input::touch::OnMenus())
    {
      const float a = 1.0f / ui_fit_y_;
      const bool right = right_side;
      edge_a = a;
      edge_b = right ? 1.0f - a : 0.0f;
      edge_ay = 1.0f; // Preserve full screen height
      edge_by = 0.0f;

      if (LogOnce(0xD200000000000003ull ^ uint64_t(right)))
        REXLOG_INFO("[sst-native] menus: the movie covers the screen's height (x{:.3f}, {})", a, right ? "kept on the right edge" : "centred, cropped at the sides");
    }

    if (capture_active_ && color_rt && color_rt->width * 10 < width_ * 9 && vertex_count <= 64)
      REXLOG_INFO("[sst-native] fit (small target {}x{}): draw {} rt {:08X} prim {} verts {} vs {:016X} depthctl {:08X}{}", color_rt->width, color_rt->height, draw_seq_, rt0, call.prim, vertex_count, vs_entry ? vs_entry->hash : 0, depthcontrol, draw_textures_);

    if (ui_fit_y_ < 1.0f && (ui_fit || draw_movie_) && LogOnce(0xD300000000000000ull ^ (uint64_t(edge_ay != 0.0f) << 1) ^ uint64_t(draw_movie_)))
      REXLOG_INFO("[sst-native] aspect: 2D fitted to the 16:9 box's height ({:.3f}){}", ui_fit_y_, edge_ay != 0.0f ? ", a layer kept on the top / bottom edge" : draw_movie_ ? ", a movie"
                                                                                                                                                                             : "");

    if (edge_ay == 0.0f || edge_a != 0.0f || cover)
      loose = 0;

    if (loose && LogOnce(0xD300000000000010ull))
      REXLOG_INFO("[sst-native] aspect: {} of {} quads in a layer on the top / bottom edge are apart from it: fitted to the 16:9 box like the texts", std::popcount(loose), vertex_count / 4);

    return {ui_fit, edge_a, edge_b, edge_ay, edge_by, loose, movie_fill, cover};
  }

  // Bind constants (256 big-endian float4s per stage + shared), textures, UI fit, viewport and scissor
  bool Renderer::SetConstantsAndViewport(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    const uint32_t dev = d.dev;
    PhaseClock &clk = d.clk;
    const ShaderEntry *vs_entry = d.vs_entry, *ps_entry = d.ps_entry;
    const ShaderVariant *ps = d.ps;
    const uint32_t target_w = d.target_w, target_h = d.target_h;
    const uint32_t first_vertex = d.first_vertex;
    const Scale2 draw_scale = d.draw_scale;
    float &cap_half_x = d.half_x, &cap_half_y = d.half_y;
    clk.Switch(kPhConstants);

    // Upload used constants once per frame; DeviceDelta compares by shader object and microcode pointer
    if (const uint32_t obj = be32(base, dev + kDevVS); obj && vs_entry)
      PublishConstantUse(guest_watch::ShaderKey(obj, be32(base, obj + 0x20)), ConstantChunkMask(vs_entry));

    if (const uint32_t obj = be32(base, dev + kDevPS); obj && ps_entry)
      PublishConstantUse(guest_watch::ShaderKey(obj, be32(base, obj + 0x18)), ConstantChunkMask(ps_entry));

    d.vsc_gpu = UploadConstants(GuestPtr(base, dev + kDevVSConstants), ConstantBytes(vs_entry));
    d.psc_gpu = UploadConstants(GuestPtr(base, dev + kDevPSConstants), ps ? ConstantBytes(ps_entry) : 16);
    const Upload shared = Allocate(512);

    if (!d.vsc_gpu || !d.psc_gpu || !shared.cpu)
      return false;

    {
      uint32_t sc[80] = {}; // [76] (c19.x): g_SstDepthFlip, [77]: g_SstFlat
      sc[77] = d.flat;

      for (int i = 0; i < 16; ++i)
      {
        sc[i] = kPlaceholder2D;
        sc[16 + i] = kPlaceholder3D;
        sc[32 + i] = kPlaceholderCube;
        sc[48 + i] = 0; // sampler
      }

      clk.Switch(kPhTextures);
      draw_composite_ = false;
      draw_movie_ = false;
      draw_textures_.clear();
      draw_texture_deferred_ = false;
      draw_reads_scene_depth_ = false;
      BindTextures(base, dev, vs_entry, ps ? ps_entry : nullptr, sc);

      // Scene depth readers determine copy size (DepthCopyShift)
      if (draw_reads_scene_depth_)
        NoteSceneDepthReader(d.color_rt ? d.color_rt->width : width_);

      if (draw_texture_deferred_ && sst::cvars::native_wait_for_textures.Get())
      {
        ++stats_.skip_texture_wait;
        return false;
      }

      // Metal: order vertex texture reads after earlier writes
      if (vs_entry && GetTextureUsage(vs_entry).mask)
        list_->VertexReadsTextures();
      clk.Switch(kPhUiFit);

      const UiFit fit = FitUi(d);
      const bool ui_fit = fit.fit;
      const float edge_a = fit.edge_a, edge_b = fit.edge_b;
      const float fit_cx = float(width_) * 0.5f, fit_cy = float(height_) * 0.5f;
      const float backdrop = ui_fit ? 1.0f : BackdropScale(d); // Superstar backdrop scale
      clk.Switch(kPhConstants);

      const uint32_t vs_bools = be32(base, dev + kDevBools);
      const uint32_t ps_bools = be32(base, dev + kDevBools + 16);
      sc[64] = (vs_bools & 0xFFFF) | (ps_bools << 16);
      sc[65] = 0; // g_SwappedTexcoords: stream order already matches Xenos
      float half_x = 0, half_y = 0;
      float alpha_ref = RegF(base, dev, RB_ALPHA_REF);
      std::memcpy(&sc[68], &alpha_ref, 4);

      // g_VertexIndexBase + SV_VertexID = Xenos index (r0.x)
      sc[69] = first_vertex;

      // Viewport and half-pixel offset
      const uint32_t vte = Reg(base, dev, PA_CL_VTE_CNTL);
      float xs = RegF(base, dev, PA_CL_VPORT_XSCALE), xo = RegF(base, dev, PA_CL_VPORT_XOFFSET);
      float ys = RegF(base, dev, PA_CL_VPORT_YSCALE), yo = RegF(base, dev, PA_CL_VPORT_YOFFSET);
      float zs = RegF(base, dev, PA_CL_VPORT_ZSCALE), zo = RegF(base, dev, PA_CL_VPORT_ZOFFSET);
      D3D12_VIEWPORT vp = {0, 0, float(target_w), float(target_h), 0, 1};

      if ((vte & 1) && xs != 0 && ys != 0 && std::isfinite(xs) && std::isfinite(ys))
      {
        vp.TopLeftX = xo - std::fabs(xs);
        vp.Width = 2 * std::fabs(xs);
        vp.TopLeftY = yo - std::fabs(ys);
        vp.Height = 2 * std::fabs(ys);
        vp.MinDepth = std::clamp(zo, 0.0f, 1.0f);
        vp.MaxDepth = std::clamp(zo + zs, 0.0f, 1.0f);

        // Reverse depth in VS (w - z, g_SstDepthFlip) to avoid Intel precision loss with MinDepth > MaxDepth
        if (zs < 0 && sst::cvars::native_depth_flip_vs.Get())
        {
          std::swap(vp.MinDepth, vp.MaxDepth);
          sc[76] = 1;
        }

        if (ys > 0 && LogOnce(0xC000000000000001ull))
          REXLOG_WARN("[sst-native] positive viewport y scale ({}): image may be flipped", ys);
      }
      else if (LogOnce(0xC000000000000000ull | vte))
      {
        REXLOG_INFO("[sst-native] viewport transform off (PA_CL_VTE_CNTL {:08X}), using full target", vte);
      }

      if (sst::cvars::native_half_pixel.Get() && vp.Width > 0 && vp.Height > 0)
      {
        half_x = 1.0f / vp.Width; // Half guest pixel in clip space
        half_y = -1.0f / vp.Height;
      }

      std::memcpy(&sc[66], &half_x, 4);
      std::memcpy(&sc[67], &half_y, 4);

      // Convert host screen positions to guest pixels using inverse target scale
      const float inv_scale[2] = {1.0f / draw_scale.x, 1.0f / draw_scale.y};
      std::memcpy(&sc[70], inv_scale, 8); // g_InvRenderScale (c17.zw)

      // g_ClipTransform (c18): scale / offset UI around center in clip space to avoid clipping outside 16:9
      {
        float ct[4] = {1.0f, 1.0f, 0.0f, 0.0f};

        if (ui_fit && vp.Width > 0 && vp.Height > 0)
        {
          const float hw = vp.Width * 0.5f, hh = vp.Height * 0.5f;
          const float vcx = vp.TopLeftX + hw, vcy = vp.TopLeftY + hh;
          ct[0] = ui_fit_x_;
          ct[1] = ui_fit_y_;
          ct[2] = (vcx - fit_cx) * (ui_fit_x_ - 1.0f) / hw;
          ct[3] = (vcy - fit_cy) * (1.0f - ui_fit_y_) / hh;

          if (edge_a != 0.0f)
            ct[0] = edge_a, ct[2] = edge_b; // Full-frame viewport

          if (fit.edge_ay != 0.0f)
            ct[1] = fit.edge_ay, ct[3] = fit.edge_by; // (full-frame viewport)

          // Scale title movie to full width, cropping vertically
          if (fit.cover)
          {
            const float c = 1.0f / std::min(ui_fit_x_, ui_fit_y_);
            ct[0] = ui_fit_x_ * c;
            ct[1] = ui_fit_y_ * c;
            ct[2] = (vcx - fit_cx) * (ct[0] - 1.0f) / hw;
            ct[3] = (vcy - fit_cy) * (1.0f - ct[1]) / hh;
          }
        }
        else if (backdrop > 1.0f && vp.Width > 0 && vp.Height > 0)
        {
          // Scale around screen center without changing depth
          const float hw = vp.Width * 0.5f, hh = vp.Height * 0.5f;
          const float vcx = vp.TopLeftX + hw, vcy = vp.TopLeftY + hh;
          ct[0] = ct[1] = backdrop;
          ct[2] = (vcx - fit_cx) * (backdrop - 1.0f) / hw;
          ct[3] = (vcy - fit_cy) * (1.0f - backdrop) / hh;
        }

        std::memcpy(&sc[72], ct, sizeof(ct));
      }

      vp.TopLeftX *= draw_scale.x;
      vp.TopLeftY *= draw_scale.y;
      vp.Width *= draw_scale.x;
      vp.Height *= draw_scale.y;
      cap_half_x = half_x;
      cap_half_y = half_y;
      std::memcpy(shared.cpu, sc, sizeof(sc));
      d.shared_cpu = shared.cpu;

      // The batch's quads apart from the layer on the edge: the plain fit
      if (fit.loose && vp.Width > 0 && vp.Height > 0)
      {
        if (const Upload loose = Allocate(512); loose.cpu)
        {
          const float hw = vp.Width * 0.5f / draw_scale.x, hh = vp.Height * 0.5f / draw_scale.y;
          const float vcx = vp.TopLeftX / draw_scale.x + hw, vcy = vp.TopLeftY / draw_scale.y + hh;
          const float ct[4] = {ui_fit_x_, ui_fit_y_, (vcx - fit_cx) * (ui_fit_x_ - 1.0f) / hw, (vcy - fit_cy) * (1.0f - ui_fit_y_) / hh};
          std::memcpy(&sc[72], ct, sizeof(ct));
          std::memcpy(loose.cpu, sc, sizeof(sc));
          d.loose_quads = fit.loose;
          d.loose_gpu = loose.gpu;
        }
      }

      d.viewport = vp;
      list_->SetViewport(vp);

      // Scissor: intersect viewport with dev+0x28C4/+0x28C8 (x | y << 16) when enabled at dev+0x2E50; SetScissorRect sub_822FD8D8
      {
        D3D12_RECT rect = {0, 0, LONG(target_w), LONG(target_h)};

        if (sst::cvars::native_scissor.Get())
        {
          const uint32_t tl = be32(base, dev + kDevScissorTL), br = be32(base, dev + kDevScissorBR);
          const LONG x0 = LONG(tl & 0x7FFF), y0 = LONG((tl >> 16) & 0x7FFF);
          const LONG x1 = LONG(br & 0x7FFF), y1 = LONG((br >> 16) & 0x7FFF);

          if (x1 > x0 && y1 > y0)
          {
            rect = {std::min(x0, LONG(target_w)), std::min(y0, LONG(target_h)), std::min(x1, LONG(target_w)), std::min(y1, LONG(target_h))};
            const bool partial = x0 > 0 || y0 > 0 || x1 < LONG(target_w) || y1 < LONG(target_h);

            if (partial)
            {
              ++stats_.scissored_draws;
            }
          }
        }

        // Fit UI scissors; extend frame-edge sides to target edges for wide layouts
        if (ui_fit && edge_a == 0.0f && fit.edge_ay == 0.0f && !fit.cover)
        {
          const LONG fw = std::min(LONG(target_w), LONG(width_));
          const LONG fh = std::min(LONG(target_h), LONG(height_));
          auto fx = [&](LONG v)
          {
            return fit_cx + (float(v) - fit_cx) * ui_fit_x_;
          };

          auto fy = [&](LONG v)
          {
            return fit_cy + (float(v) - fit_cy) * ui_fit_y_;
          };

          // Use original scissor X sides for wide HUD geometry clipped by window registers
          D3D12_RECT raw = rect;
          bool raw_x = false;

          if (sst::cvars::native_scissor.Get() && be32(base, dev + kDevScissorEnable))
          {
            for (int i = 0; i < 4; ++i)
              (&raw.left)[i] = LONG(int32_t(be32(base, dev + kDevScissorRect + 4 * i)));

            raw_x = raw.right > raw.left && raw.bottom > raw.top && raw.left > 0 && (raw.left > fw || raw.right > fw + 1);
          }

          if (raw_x)
            rect = {LONG(std::floor(fx(raw.left))), raw.top <= 0 ? 0 : LONG(std::floor(fy(std::min(raw.top, fh)))), LONG(std::ceil(fx(raw.right))), raw.bottom >= fh ? LONG(target_h) : LONG(std::ceil(fy(raw.bottom)))};
          else
            rect = {rect.left <= 0 ? 0 : LONG(std::floor(fx(rect.left))), rect.top <= 0 ? 0 : LONG(std::floor(fy(rect.top))), rect.right >= fw ? LONG(target_w) : LONG(std::ceil(fx(rect.right))), rect.bottom >= fh ? LONG(target_h) : LONG(std::ceil(fy(rect.bottom)))};

          rect.left = std::clamp(rect.left, LONG(0), LONG(target_w));
          rect.right = std::clamp(rect.right, rect.left, LONG(target_w));
        }

        if (capture_active_)
        {
          const uint32_t tl = be32(base, dev + kDevScissorTL), br = be32(base, dev + kDevScissorBR);
          REXLOG_INFO("[sst-native] F9 draw {} scissor guest {}x{}-{}x{} -> {}x{}-{}x{} (target {}x{}, {})", draw_seq_, tl & 0x7FFF, (tl >> 16) & 0x7FFF, br & 0x7FFF, (br >> 16) & 0x7FFF, int(rect.left), int(rect.top), int(rect.right), int(rect.bottom), target_w, target_h, ui_fit ? "fitted" : "not fitted");
        }

        rect = Scaled(rect, draw_scale);
        list_->SetScissor(rect);
      }
    }

    d.shared_gpu = shared.gpu;
    return true;
  }

  // Bind draw state and record the draw
  void Renderer::RecordDraw(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const uint32_t dev = d.dev;
    const bool rt_mode = d.rt_mode;
    HostRT *color_rt = d.color_rt, *depth_rt = d.depth_rt;
    d.clk.Switch(kPhRecord);
    const float light = float(std::clamp(sst::cvars::court_shadowless_light.Get(), 0, 100)) / 100.0f;
    const float blend_factor[4] = {d.court_dark ? light : RegF(base, dev, RB_BLEND_RED), d.court_dark ? light : RegF(base, dev, RB_BLEND_RED + 1), d.court_dark ? light : RegF(base, dev, RB_BLEND_RED + 2), d.court_dark ? 1.0f : RegF(base, dev, RB_BLEND_RED + 3)};
    list_->SetBlendFactor(blend_factor);

    if (rt_mode)
    {
      SetRTState(*color_rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
      color_rt->uniform = false; // Target modified

      if (depth_rt)
      {
        SetRTState(*depth_rt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        depth_rt->uniform = false;
      }

      // Keep the target pair nonzero (0 means rebind); use 64-bit arithmetic to avoid overflow
      const uint64_t pair = ((uint64_t(RtRtv(color_rt->view)) + 1) << 32) | (depth_rt ? depth_rt->view + 1 : 0);

      if (pair != pass_pair_)
      {
        const uint32_t rt0 = be32(base, dev + kDevRT0);
        const bool scene = scene_surfaces_.count(rt0) != 0;
        frame_had_scene_ |= scene;
        MarkPass(rt0, color_rt->width, color_rt->height, scene ? 1 : shadow_surfaces_.count(rt0) ? 2
                                                                                                 : 0);
        pass_pair_ = pair;
        in_scene_pass_ = scene;
        in_shadow_pass_ = !scene && shadow_surfaces_.count(rt0) != 0;
      }

      if (pair != bound_targets_)
      {
        list_->SetTargets(RtRtv(color_rt->view), depth_rt ? RtDsv(depth_rt->view) : gfx::CommandList::kNoView);
        bound_targets_ = pair;
      }

      last_color_rt_ = color_rt;
    }

    list_->SetTopology(d.topology);

    // Split scene pass at sst_native_scene_split % of prior frame's draws; next pass loads stored contents
    if (rt_mode && in_scene_pass_)
    {
      const int32_t pct = sst::cvars::native_scene_split.Get();

      if (pct > 0 && pct < 100 && scene_draws_last_ >= 64 && scene_draws_frame_ == uint32_t(uint64_t(scene_draws_last_) * uint32_t(pct) / 100))
        list_->SplitPass();

      ++scene_draws_frame_;
    }

    if (rt_mode && (in_scene_pass_ || in_shadow_pass_) && d.vs_entry)
    {
      Stats::VsLoad &l = (in_scene_pass_ ? stats_.scene_vs : stats_.shadow_vs)[d.vs_entry->hash];
      ++l.draws;
      l.vertices += d.draw_count;
      l.entry = d.vs_entry;
    }

    if (rt_mode && (in_scene_pass_ || in_shadow_pass_) && sst::cvars::native_model_stats.Get())
    {
      const uint32_t key = ModelFileId(FirstStreamPhys(d)) << 1 | (Skinned(d.vs_entry) ? 1u : 0u);
      Stats::ModelLoad &l = (in_scene_pass_ ? stats_.scene_models : stats_.shadow_models)[key];
      ++l.draws;
      l.indices += d.draw_count;
      l.vertices += d.draw_indexed && d.vmax >= d.vmin ? d.vmax - d.vmin + 1 : d.draw_count;
    }

    list_->SetPipeline(*d.pso);
    list_->SetDrawConstants(d.vsc_gpu, d.psc_gpu, d.shared_gpu);
    DebugMarkDraw(d);
    NoteDraw(d.vs_entry ? d.vs_entry->hash : 0, d.ps_entry ? d.ps_entry->hash : 0);

    const bool counted = draw_sample_frame_ && rt_mode && in_scene_pass_ && MarkDraw(d, color_rt ? color_rt->width * color_rt->height : 0);

    if (d.loose_quads && d.draw_indexed && d.convert)
    {
      // Group consecutive quads of the same type (6 indices each)
      const uint32_t quads = d.draw_count / 6;

      for (uint32_t q = 0; q < quads;)
      {
        const bool loose = (d.loose_quads >> q) & 1;
        uint32_t end = q + 1;

        while (end < quads && bool((d.loose_quads >> end) & 1) == loose)
          ++end;

        list_->SetDrawConstants(d.vsc_gpu, d.psc_gpu, loose ? d.loose_gpu : d.shared_gpu);
        list_->DrawIndexed(6 * (end - q), 6 * q, 0);
        q = end;
      }
    }
    else if (d.draw_indexed)
      list_->DrawIndexed(d.draw_count, 0, d.convert || d.rect_list ? 0 : -int32_t(d.vmin));
    else
      list_->Draw(d.draw_count, 0);

    if (counted && list_->TookCount())
      draw_marks_[frame_res_].back().sample = draw_samples_used_[frame_res_]++;

    ++stats_.drawn;

    if (!d.ps)
      ++stats_.depth_only;
  }
}