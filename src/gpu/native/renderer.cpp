// Native renderer: setup, shutdown, upload memory, frame begin / end, stats

#include "gpu/native/shadow_skip.h"
#include "game/court_data.h"
#include "gpu/native/parallel_pool.h"
#include "perf/thermal.h"
#include "gpu/native/renderer_internal.h"
#include "gpu/native/app_memory.h"
#include "debug/guest_heaps.h"
#include "perf/thread_cpu.h"
#include "gpu/native/pipeline_workers.h"
#include "gpu/native/renderer_debug.h"

#include "gpu/native/dxc.h"
#include "menu/video_settings.h"
#include "window/window_fit.h"

#if defined(_WIN32)
#include "gpu/native/gfx/d3d12/d3d12_gfx.h"
#endif

SST_CVAR(bool, native_vertex_fast_path, true, "Native renderer: decode all-float vertex data (skinned characters' morph output) with a per-draw plan instead of per element (CPU load); false: per element as before");
SST_CVAR(bool, native_quads, true, "Native renderer: draw QUADLIST / TRIFAN primitives (converted to triangle lists). Off until textures work: full-screen passes would cover the scene");
SST_CVAR(bool, native_debug_shading, false, "Native renderer: replace the game's pixel shaders with distance bands (checks geometry independently of lighting / textures)");
SST_CVAR(bool, native_half_pixel, true, "Native renderer: shift geometry by half a pixel (D3D9 pixel centres)");
#if defined(__ANDROID__)
SST_CVAR(bool, native_gpu_one_ahead, true, "Native renderer: before submitting a frame, wait until the GPU has finished the previous one, so at most one frame is queued ahead of the GPU and the presenter's copy and paint are not stuck behind several frames (GPU latency); false: up to three frames queued");
#else
SST_CVAR(bool, native_gpu_one_ahead, false, "Native renderer: before submitting a frame, wait until the GPU has finished the previous one, so at most one frame is queued ahead of the GPU and the presenter's copy and paint are not stuck behind several frames (GPU latency); false: up to three frames queued");
#endif
SST_CVAR(bool, native_gpu_wait_after_submit, true, "With sst_native_gpu_one_ahead: hand the frame to the GPU first, then wait for the previous one, so the GPU goes straight on to the next frame. false = wait first (the GPU idles for a moment every frame)");
SST_CVAR(bool, native_memexport, true, "Native renderer: run memory-export (morph) vertex shaders on the CPU so characters' faces and morphing meshes appear");
SST_CVAR(bool, native_present_queue, true, "Native renderer (render thread): show every frame once, in order, keeping one in reserve after a late frame (smooth, ~1 frame more latency). false = always show the newest frame");
SST_CVAR(bool, native_geo_copy_at_end, true, "Native renderer: geometry stored in the cache this frame is copied into it at the frame's end, all together (not one copy in the middle of the drawing each - every one breaks the GPU's render pass)");
SST_CVAR(bool, native_upload_prepass, true, "Native renderer: the frame's texture uploads are recorded apart and run before its drawing, in the same submission (not one copy in the middle of the drawing each - every one breaks the GPU's render pass)");
SST_CVAR(bool, native_morph_reuse, true, "Native renderer: morph output (skinned characters) decoded once a frame and reused by later draws of the same vertices (shadow map, scene), unless a memexport wrote there since");
SST_CVAR(bool, native_direct_blend, true, "Native renderer: the game's blend shape shaders run as plain code on the CPU instead of through the shader interpreter (same result, compared now and then; memexport_blend.h)");
SST_CVAR(bool, native_decode_used_only, true, "Native renderer: of a morphing mesh drawn with a lighter index buffer (MODEL DETAIL LOW), only the vertices that one uses are decoded");
SST_CVAR(bool, native_parallel_decode, true, "Native renderer: decode the vertices of big draws (1024+) on several threads (render thread time)");
SST_CVAR(bool, native_ui_fit_3d_verdict, true, "Native renderer: a vertex shader whose big draws in a target measured 3D 64 times and never flat is measured for the UI fit only every 32nd draw after (CPU load)");
SST_CVAR(bool, native_ui_fit_cache, true, "Native renderer: keep UI-fit measurements by shader, constants and vertex bytes, so an unchanged draw isn't run on the CPU again each frame (CPU load); false: measured every time");
#if defined(__ANDROID__)
SST_CVAR(bool, native_shader_halves, true, "Native renderer (Vulkan drivers with VK_EXT_graphics_pipeline_library, such as Turnip): compile each shader on its own when the game creates it, and link two of them at a draw in under a millisecond, instead of compiling the pair at its first draw while the game waits. false = as before");
#else
SST_CVAR(bool, native_shader_halves, false, "Native renderer (Vulkan drivers with VK_EXT_graphics_pipeline_library): compile each shader on its own when the game creates it, and link two of them at a draw in under a millisecond, instead of compiling the pair at its first draw");
#endif
SST_CVAR(bool, native_prepare_all_shaders, true, "With sst_native_shader_halves: compile every shader of the shader pack in the background, once per install, so no court meets one for the first time. false = only those the game creates");
SST_CVAR(bool, native_optimise_pipelines, true, "With sst_native_shader_halves: compile the whole pipeline in the background once its linked version draws, and use that instead (a little less work for the GPU). false = keep the linked ones");
SST_CVAR(int32_t, native_loading_hold_s, 120, "Native renderer: for 15 s after a court comes on, hold the game while pipelines it just needed compile (the court comes on only once it is complete), up to this many seconds per court (at most 300); 0 = never (materials pop in instead)");
SST_CVAR(int32_t, native_present_wait_ms, 4, "Native renderer: at a swap, wait up to this long for the render thread to finish a new frame before showing the previous one again (0 = never wait)");
SST_CVAR(int32_t, native_geometry_cache_mb, 384, "Native renderer: video memory for decoded vertex / index data kept between frames (0 = decode every draw)");
SST_CVAR(int32_t, native_slow_frame_ms, 0, "Native renderer, debug: log any frame whose render-thread work takes at least this many ms, with what it spent the time on (0 = off; 25 is a good value)");
SST_CVAR(bool, native_geometry_watch, true, "Native renderer: trust cached geometry across frames while the write watch reports its guest pages unwritten (hashed again every 60 frames); false: hash every cached buffer once a frame as before");
SST_CVAR(bool, native_pipeline_async, true, "Native renderer: create new pipelines on background threads (a draw whose pipeline isn't ready yet is skipped for those frames instead of stalling)");
SST_CVAR(bool, native_pipeline_library, true, "Native renderer: keep created pipelines in cache/pipelines.bin so later runs load them instead of compiling");
SST_CVAR(int32_t, native_rt_trace_auto, 1800, "Native renderer debug: trace one frame automatically once this many frames of the 3D scene have been drawn (0 = never)");
SST_CVAR(int32_t, native_rt_trace, 0, "Native renderer debug: log the render-target passes, clears and resolves of this frame number (F10 traces the next frame)");
SST_CVAR(bool, native_render_targets, true, "Native renderer: emulate render targets and resolves (shadows, bloom, post-processing). false = everything drawn straight into the output (the earlier mode, with --sst_native_rt choosing targets)");
SST_CVAR(bool, native_memexport_async, true, "Native renderer: run memory-export (morph) shaders on a background thread; draws reading their output wait for them");
SST_CVAR(bool, native_diagnostics, false, "Native renderer debug: extra consistency checks on morph (face) output (costs CPU time)");
SST_CVAR(bool, native_memexport_cache, true, "Native renderer: skip a memory-export draw when its inputs and previous output are unchanged");
SST_CVAR(bool, gpu_morph_prev, true, "Native renderer, --sst_gpu_memexport=frame (battery): a draw reading last frame's morph output (replays) reads it from that run's GPU output instead of putting the memexport on the CPU too for 30 s. false = as before");
SST_CVAR(bool, gpu_memexport_cpu, false, "Native renderer, --sst_gpu_memexport=frame: run every memory-export shader on the CPU as well (normally only the sampled runs, for the comparison, and the ones the GPU can't do)");
// D3D12 on NVIDIA and D3D12 / Vulkan on Intel UHD 630 matched the CPU. D3D12 / Vulkan probe at startup and fall back to CPU on errors over 1%.
#if defined(__ANDROID__)
// Adreno 619: the GPU is the limit there, and skinning on it cost ~1.7 ms a frame that the pass timings don't show; the small cores have room for it
SST_CVAR(std::string, gpu_memexport, "off", "Native renderer: memory-export (morph / skinning) shaders on the GPU (Metal, D3D12, Vulkan). off; verify: the CPU still does the work, a sample of its runs is repeated on the GPU and the outputs compared (the log's \"memexport GPU check\" line) - on a kernel specialised to each shader where it can be; verify-generic: the same on the generic kernel only; frame: every run also on the GPU in the frame's pre-pass, sampled ones compared after the frame");
#else
SST_CVAR(std::string, gpu_memexport, "frame", "Native renderer: memory-export (morph / skinning) shaders on the GPU (Metal, D3D12, Vulkan). off; verify: the CPU still does the work, a sample of its runs is repeated on the GPU and the outputs compared (the log's \"memexport GPU check\" line) - on a kernel specialised to each shader where it can be; verify-generic: the same on the generic kernel only; frame: every run also on the GPU in the frame's pre-pass, sampled ones compared after the frame");
#endif
SST_CVAR(std::string, native_memexport_dump, "", "Native renderer debug: write the first few runs of each memory-export (morph) shader to this folder (microcode, constants, fetch constants, indices, input vertex data and the output) for offline benchmarking of the interpreter");
SST_CVAR(int32_t, native_memexport_threads, -1, "Native renderer: extra threads for memory-export (morph) shaders; -1 = automatic (half the CPU threads minus one, at most 6)");
SST_CVAR(bool, native_check_vs, false, "Native renderer debug: run the vertex shaders of face (morph) draws on the CPU too and log vertices that jump on screen while the mesh stays put");
SST_CVAR(bool, native_check_vs_all, false, "Native renderer debug: like sst_native_check_vs for every draw (slow)");
SST_CVAR(bool, native_depth_flip_vs, true, "Native renderer: flip the game's reversed depth in the vertex shader (z = w - z) instead of with an inverted viewport depth range, which loses small depth gaps on Intel GPUs (eyes, moustaches, decals)");
SST_CVAR(std::string, native_trace_vs, "", "Native renderer debug: log the state of draws with this vertex shader hash (16 hex digits): vertex streams, decoded vertices, textures (first 40)");
SST_CVAR(std::string, native_skip_vs, "", "Native renderer debug: skip draws with this vertex shader hash (16 hex digits)");
SST_CVAR(bool, native_debug_markers, false, "Native renderer debug: label every draw for RenderDoc / PIX (shader hashes, depth / colour state)");
SST_CVAR(bool, native_debug_bisect, false, "Native renderer debug: find the pixel shader that draws something wrong. Home = start (takes the pixel shaders drawn since the last stop; half of them are hidden), Page Up = the problem is still visible, Page Down = the problem is gone, End = stop. Each step is logged");
SST_CVAR(bool, native_skip_blended, false, "Native renderer debug: skip alpha-blended draws (effects, glows, light beams), which look like solid white shapes until textures are emulated");
SST_CVAR(bool, native_check_late_writes, false, "Native renderer debug: report draws whose index / vertex data the game changes after issuing the draw (within the frame)");
SST_CVAR(int32_t, native_capture_frame, 0, "Native renderer debug: capture this frame number (as F9 does): every draw's vertex positions from the GPU are compared with the original shader run on the CPU. -1 = every frame, logging only disagreements (slow)");
SST_CVAR(bool, native_ui_fit, true, "Native renderer: keep 2D UI in a 16:9 box at other aspect ratios (debug: false stretches it, to tell UI fitting apart from game-side issues)");
SST_CVAR(bool, native_ui_fit_skip_3d, true, "Native renderer, wide aspect ratios: don't measure depth-tested draws of the 3D scene on the CPU for UI fitting (they are 3D, never fitted; saves render-thread time in busy stadiums). Debug: false measures them as before");
SST_CVAR(bool, native_wide_targets, true, "Native renderer: render targets take the display's shape (2520x1080 at 21:9 and 1080p) instead of a 16:9 image stretched to it");
SST_CVAR(bool, native_bloom_guest_size, true, "Native renderer: draw the glow / bloom chain (320x180 down to 20x11) at the game's own size, only widened at wide aspect ratios. Its blur shaders space their taps for that size, so scaled up with RESOLUTION a thin glow turned into several separate faded copies. false = scale it like the rest (debug / comparison)");
// (off on Apple too: the slow RGB10A2 passes were safe-math copy shaders, and 16 bits doubled those targets' tile stores)
SST_CVAR(bool, native_10bit_as_16, false, "Native renderer: the game's full-size 10-bit targets (2_10_10_10) and their copies at 16 bits per channel (once thought faster on Apple GPUs)");
SST_CVAR(bool, native_merge_split_resolves, true, "Native renderer: the 3D scene's copies, which the game resolves in two halves (the Xbox's tiles), made as one whole-width copy at the first half once the pattern is seen (the second skipped if nothing was drawn between)");
// (off: splitting moved the GPU's vertex time rather than removing it, and added ~20 MB of stores and loads a frame)
SST_CVAR(int32_t, native_scene_split, 0, "Native renderer: the 3D scene's render pass is ended after this percentage of last frame's scene draws and continued in a second one, so the GPU works on the second part's vertices (binning) while it shades the first part's pixels - on tile-based GPUs (Apple) a pass's pixel work waits for all of its vertex work. 0 = one pass");
SST_CVAR(bool, native_layout_cache, true, "Native renderer (CPU): keep each vertex shader's input layout by its live fetch instructions instead of working it out for every draw");
SST_CVAR(bool, native_weld, true, "Native renderer: model draws share vertices whose inputs to the vertex shader are the same (no change on screen; Sonic's shadows ~6x fewer vertices)");
SST_CVAR(double, model_lod_ratio, 0.5, "MODEL DETAIL: the share of a court model's triangles the simplifier aims for");
SST_CVAR(double, model_lod_ratio_npc, 0.3, "MODEL DETAIL MEDIUM / LOW: the share of the triangles the simplifier aims for in the courts' animated people and scenery (skinned draws that aren't the players)");
SST_CVAR(double, model_lod_error_npc, 0.02, "MODEL DETAIL MEDIUM / LOW: the most the courts' animated people's and scenery's shape may move, relative to the size of the piece");
SST_CVAR(std::string, model_lod_tight_chars, "eggman", "MODEL DETAIL LOW: characters (their folder names, comma-separated) whose clothes and the bodies under them are close layers: simplified within sst_model_lod_error_tight instead of the characters' error, so the layers don't cross");
SST_CVAR(double, model_lod_error_tight, 0.005, "MODEL DETAIL LOW: the most the shape of sst_model_lod_tight_chars' characters may move, relative to the size of the piece (the courts' value)");
SST_CVAR(bool, model_lod_blended_court, true, "MODEL DETAIL: the courts' static blended draws that write depth are simplified too (After Burner's court is mostly those). Exact attribution prevents racket strings sharing a 64 KB page with court data from being classified as court geometry");
SST_CVAR(double, model_lod_uv_weight, 1.0, "MODEL DETAIL: how much moving a vertex's texture coordinates counts in the simplifier's error (0: only the shape; 1: a whole texture's width counts as the piece's size)");
SST_CVAR(bool, model_lod_opaque_only, true, "MODEL DETAIL: only solid draws are simplified - not alpha-tested ones (rackets' strings, leaves), blended ones (decals, glass), ones without depth writes (skies) or with a depth bias (decals); those are welded only");
SST_CVAR(double, model_lod_ratio_char, 0.25, "MODEL DETAIL LOW: the share of a character model's triangles the simplifier aims for (the Wii / PS2 have ~1/3)");
SST_CVAR(double, model_lod_error, 0.03, "MODEL DETAIL LOW: the most a character model's shape may move, relative to the size of the piece");
SST_CVAR(double, model_lod_error_court, 0.005, "MODEL DETAIL: the most a court model's shape may move, relative to its size (court pieces are large)");
SST_CVAR(int32_t, native_lod_budget, 60000, "MODEL DETAIL / weld: vertices a frame copied for the builder thread (a court's first frame has more; the rest wait)");
SST_CVAR(bool, native_model_stats, true, "Native renderer (diagnostics): count the 3D scene's and the shadow maps' draws / vertices by the model file (.gog) they come from, in the log");
SST_CVAR(bool, native_present_from_target, true, "Native renderer (battery): the present reads the game's finished frame target directly instead of the front-buffer copy the game makes of it - one full-screen copy fewer a frame. The copy still runs if anything else needs it");
SST_CVAR(bool, native_scene_direct, true, "Native renderer (battery): the 3D scene's copy - the texture the frame's composite samples - not made; its draws sample the scene's target itself (kept at the frame's 720 lines for that), and the copy is made later only if the target changes in part while the copy may still be needed (otherwise the target hands its texture over to the copy)");
SST_CVAR(bool, native_uniform_copies, true, "Native renderer (battery): a resolve whose source holds one value everywhere (VIDEO > BLOOM OFF's black glow targets, a depth cleared and copied before anything is drawn) clears its destination instead of copying - or does nothing when the destination holds that value already");
#if defined(__ANDROID__)
SST_CVAR(bool, native_present_swap, true, "Native renderer (Vulkan): the game's finished frame goes to the screen as it is - its target and the display's image trade places each frame - instead of being copied once more. With BLOOM off and BRIGHTNESS 50 only; needs sst_native_present_from_target");
#else
SST_CVAR(bool, native_present_swap, false, "Native renderer (Vulkan): the game's finished frame goes to the screen as it is - its target and the display's image trade places each frame - instead of being copied once more. With BLOOM off and BRIGHTNESS 50 only; needs sst_native_present_from_target");
#endif
SST_CVAR(bool, native_frame_16bit, true, "Native renderer: draw the game's final 8-bit image (the full-size target the 3D scene, bloom and UI are combined in) and its copies at 16 bits per channel, so bloom halos fade smoothly instead of in bands. false = 8 bits, as on the Xbox 360");
SST_CVAR(int32_t, court_shadowless_light, 85, "COURT SHADOWS OFF: the court and its scenery drawn at this percent of their light (as the PS2 / Wii versions' courts, which have no cast shadows; 100 = as lit)");
#if defined(__ANDROID__)
SST_CVAR(int32_t, native_draw_sample, 150, "Native renderer diagnostics: on 1 frame in this many, the 3D scene's draws are timed on the GPU one by one and their pixels counted (the log's \"3D scene's GPU time by draw\"). 0 = never");
#else
SST_CVAR(int32_t, native_draw_sample, 0, "Native renderer diagnostics: on 1 frame in this many, the 3D scene's draws are timed on the GPU one by one and their pixels counted (the log's \"3D scene's GPU time by draw\"). 0 = never");
#endif
SST_CVAR(int32_t, native_pass_sample, 32, "Native renderer: GPU time by pass measured on 1 frame in this many (each measured frame costs a little GPU time on MoltenVK)");
SST_CVAR(bool, native_wait_for_textures, true, "Native renderer: a draw whose texture is still waiting for its upload (a screen loading many textures at once spreads them over frames) is left out until the texture is there, instead of drawn with a white placeholder");
SST_CVAR(bool, native_shimmer_occlusion, true, "Native renderer: After Burner's heat shimmer layer (320x240) gets the 3D scene's depth and its sprites test it, so a jet's shimmer doesn't bend what stands in front of the jet (the game draws it with no depth test)");
SST_CVAR(bool, native_glow_occlusion, true, "Native renderer: the glow layer (bloom source) gets the 3D scene's depth, so the ball's marker and trail glow is hidden behind what hides the ball (the game clears that depth to 0: its glow showed through everything)");
SST_CVAR(bool, native_present_timing, false, "Native renderer diagnostics: on 1 frame in 32 for the first ~4 minutes, the present copy done a second time in a pass of its own (same pixels), to time it apart");
SST_CVAR(bool, native_clear_padding_rows, true, "Native renderer: a clear over the 720 lines of a surface rounded up to 736 (EDRAM) counts as a clear of all of it - the rows below are never used - so it is done by the next render pass's load instead of a pass of its own");
SST_CVAR(bool, native_lazy_resolve_clears, true, "Native renderer: the clears a resolve asks for after its copy wait until the target is next used (dropped if the game clears all of it first, one whole clear once they cover it): the 3D scene's per-tile clears no longer each load, clear and store the target");
SST_CVAR(bool, native_bloom_smooth_half, true, "Native renderer (battery): the smooth bloom image (sst_native_bloom_smooth) stored at half the frame's size, the final image's filtering doing the rest (it is a soft image: the same look, a quarter of the pixels written)");
SST_CVAR(bool, native_depth_copy_reduce, true, "Native renderer (battery): the 3D scene's depth copy (read by the glow layer) made at 1/2 or 1/4 of the frame's size while nothing larger than that samples it");
SST_CVAR(bool, native_bloom_smooth, true, "Native renderer: store the game's final bloom image at the frame's size, upscaled with a smooth (cubic) filter, so bloom halos fade without the rings of a 320x180 image magnified with plain bilinear filtering");
SST_CVAR(bool, native_fringe_depth, true, "Native renderer: soft-edged see-through parts of models (Eggman's moustache, hair) also write depth where they are mostly opaque, so see-through scenery drawn after them (a waterfall behind) no longer shows over them. false = the game's own behaviour");
SST_CVAR(bool, present_dither, true, "Native renderer: add a faint noise (+-1 8-bit step) when presenting, hiding banding in smooth gradients on 8-bit displays");
SST_CVAR(bool, native_scissor, true, "Native renderer: apply the game's scissor rectangle (menus clip panels with it)");

// VIDEO page settings (src/menu/graphics_menu.cpp)
SST_CVAR(std::string, native_rt, "auto", "Native renderer: which render targets draw into the output until render targets are emulated: auto (viewport covers 1280x720), all, or a size as logged in 'render target' lines (e.g. 640x736)");

namespace sst::native
{
  namespace
  {
    // The renderer's own shaders, composed from src/gpu/native/renderer_shaders by CMake (renderer_shader_sources.inc)
    struct RendererShaderSource
    {
      const char *name;
      const wchar_t *profile;
      const char *source;
    };

#include "renderer_shader_sources.inc"

#if defined(SST_PREBUILT_RENDERER_SPIRV)
    // Their SPIR-V, compiled at build time with the host's DXC (iOS has no runtime compiler): renderer_shaders_spirv.inc
    struct RendererShaderBlob
    {
      const char *name;
      const uint8_t *data;
      size_t size;
    };

#include "renderer_shaders_spirv.inc"
#endif
  }
}

namespace sst::native
{
  using namespace renderer_detail;

  void SetGuestOverlays(const GuestOverlay *overlays, uint32_t count)
  {
    t_overlays = overlays;
    t_overlay_count = overlays ? count : 0;
  }

  // setup
  bool Renderer::Initialize(std::unique_ptr<gfx::Device> device, ShaderCache *shaders, const uint8_t *physical_membase, uint32_t width, uint32_t height)
  {
    InstallMemoryGuards(); // (iOS: app_memory.h)

    gfx_ = std::move(device);
    physical_membase_ = physical_membase;

    if (!gfx_)
      return false;

    // Guest physical memory is writable host memory; memexport writes into it
    {
      int32_t threads = sst::cvars::native_memexport_threads.Get();

      if (threads < 0)
#if defined(__ANDROID__)
        threads = std::clamp(int32_t(std::thread::hardware_concurrency()) / 2, 0, 6);
#else
        threads = std::clamp(int32_t(std::thread::hardware_concurrency()) / 2 - 1, 0, 6);
#endif

      memexport_ = std::make_unique<MemexportRunner>(const_cast<uint8_t *>(physical_membase), uint32_t(std::min(threads, 16)));
      memexport_->direct_blend = sst::cvars::native_direct_blend.Get();
      REXLOG_INFO("[sst-native] memexport: {} worker threads, blend shapes {}", memexport_->worker_threads(), memexport_->direct_blend ? "directly" : "by the interpreter");
    }

#if defined(_WIN32)
    if (ID3D12Device *d3d = gfx::d3d12::NativeDevice(*gfx_))
    {
      static Renderer *diagnostics = nullptr;
      diagnostics = this;

      sst::gpu::SetDiagnosticsDevice(d3d, [](uint64_t frame, uint32_t draw)
                                     { return diagnostics ? diagnostics->DrawLabel(frame, draw) : std::string(); });
    }
#endif

    shaders_ = shaders;
    width_ = width;
    height_ = height;

    // View tables: shader-visible SRVs / samplers (bindless), RTVs (outputs, then render targets), DSVs (output depth, then depth targets)
    gfx::TableSizes tables = {kSrvHeapSize, kSamplerHeapSize, kOutputs + kRtRtvCount, 1 + kRtDsvCount};
#if defined(SST_APP_MEMORY_LIMITED)
    // iOS: 16384 textures per table (a court uses a few hundred); every Metal pipeline describes the whole table, so smaller tables mean smaller pipelines
    tables.srv = std::min<uint32_t>(tables.srv, 16384);
#endif

    if (!gfx_->CreateTables(tables) || !gfx_->CreateLayouts())
    {
      REXLOG_ERROR("[sst-native] failed to create the descriptor tables / root signatures");
      return false;
    }

    // Outputs + RTVs
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = kOutputFormat;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    for (uint32_t i = 0; i < kOutputs; ++i)
    {
      outputs_[i] = gfx_->CreateTexture(desc, D3D12_RESOURCE_STATE_COPY_SOURCE);

      if (!outputs_[i])
        return false;

      gfx_->WriteRtv(Rtv(i), *outputs_[i], nullptr);
      output_view_[i] = Rtv(i);
      output_format_[i] = uint32_t(kOutputFormat);
      output_scale_[i] = Scale2{};
    }

    list_ = gfx_->CreateCommandList(kSlots);

    if (!list_)
      return false;

    upload_list_ = gfx_->CreateCommandList(kSlots); // (none: uploads go into list_ as before)

    // Depth
    desc.Format = kDepthFormat;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = kDepthFormat;
    clear.DepthStencil.Depth = 1.0f;
    depth_ = gfx_->CreateTexture(desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear);

    if (!depth_)
      return false;

    gfx_->WriteDsv(kOutputDsv, *depth_, nullptr);
    CreateDebugPixelShader();
    CreateTimestampQueries();

    if (!CreateBlitResources())
      REXLOG_WARN("[sst-native] render-target resources unavailable: drawing into the output only");

    if (!CreateDescriptorsAndPlaceholders())
    {
      REXLOG_ERROR("[sst-native] failed to create placeholder textures");
      return false;
    }

    textures_ = std::make_unique<TextureCache>();
    textures_->Initialize(*gfx_, physical_membase, kSrvReserved, tables.srv - kSrvReserved, kSamplerReserved, tables.sampler - kSamplerReserved);
    return true;
  }

  bool Renderer::CreateDescriptorsAndPlaceholders()
  {
    // White 1x1 placeholders: 2D, 3D, cube (6 faces)
    struct Placeholder
    {
      D3D12_RESOURCE_DIMENSION dim;
      UINT16 depth_or_array;
      D3D12_SRV_DIMENSION view;
      uint32_t heap_index;
    } const kinds[] = {
        {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, D3D12_SRV_DIMENSION_TEXTURE2D, kPlaceholder2D},
        {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1, D3D12_SRV_DIMENSION_TEXTURE3D, kPlaceholder3D},
        {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 6, D3D12_SRV_DIMENSION_TEXTURECUBE, kPlaceholderCube},
        {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1, D3D12_SRV_DIMENSION_TEXTURE3D, kPlaceholder3DBlack},
    };

    // One upload buffer: 9 subresources, 512 bytes each (aligned for copies); the last one is black
    gfx::BufferRef staging = gfx_->CreateBuffer(9 * 512, gfx::HeapType::kUpload, D3D12_RESOURCE_STATE_GENERIC_READ);

    if (!staging)
      return false;

    std::memset(staging->cpu, 0xFF, 8 * 512);
    std::memset(staging->cpu + 8 * 512, 0, 512);

    // Zero buffer for missing vertex inputs (also upload heap; never written)
    zero_buffer_ = gfx_->CreateBuffer(256, gfx::HeapType::kUpload, D3D12_RESOURCE_STATE_GENERIC_READ);

    if (!zero_buffer_)
      return false;

    std::memset(zero_buffer_->cpu, 0, 256);
    list_->Begin(0, "sst placeholders");
    uint32_t staging_index = 0;

    for (const Placeholder &k : kinds)
    {
      D3D12_RESOURCE_DESC td = {};
      td.Dimension = k.dim;
      td.Width = 1;
      td.Height = 1;
      td.DepthOrArraySize = k.depth_or_array;
      td.MipLevels = 1;
      td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      td.SampleDesc.Count = 1;
      gfx::TextureRef tex = gfx_->CreateTexture(td, D3D12_RESOURCE_STATE_COPY_DEST);

      if (!tex)
        return false;

      const UINT subresources = k.dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : k.depth_or_array;

      for (UINT s = 0; s < subresources; ++s)
      {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
        fp.Offset = 512 * staging_index++;
        fp.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256};
        list_->CopyBufferToTexture(*tex, s, *staging, fp);
      }

      list_->Barrier(*tex, D3D12_RESOURCE_STATE_COPY_DEST, kShaderRead);

      D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      sd.ViewDimension = k.view;
      sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

      if (k.view == D3D12_SRV_DIMENSION_TEXTURE2D)
        sd.Texture2D.MipLevels = 1;

      if (k.view == D3D12_SRV_DIMENSION_TEXTURE3D)
        sd.Texture3D.MipLevels = 1;

      if (k.view == D3D12_SRV_DIMENSION_TEXTURECUBE)
        sd.TextureCube.MipLevels = 1;

      gfx_->WriteSrv(k.heap_index, *tex, sd);
      placeholder_textures_.push_back(tex);
    }

    // Fill the rest of the reserved slots with the 2D placeholder so any index is valid
    {
      D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      sd.Texture2D.MipLevels = 1;

      for (uint32_t i = 4; i < kSrvReserved; ++i)
        gfx_->WriteSrv(i, *placeholder_textures_[0], sd);
    }

    // Samplers: linear wrap everywhere
    D3D12_SAMPLER_DESC smp = {};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;

    for (uint32_t i = 0; i < kSamplerReserved; ++i)
      gfx_->WriteSampler(i, smp);

    list_->End();
    gfx_->WaitFence(gfx_->Submit(*list_));
    return true;
  }

  void Renderer::Shutdown()
  {
    if (memexport_)
      CollectMemexports(true);

    if (gfx_)
      gfx_->WaitFence(gfx_->LastSubmitted());

    // finishes compiles, saves the pipeline cache
    pipeline_workers_.reset();
    pending_pipelines_.clear();
    optimising_.clear();
    pipelines_.clear();

    if (textures_)
      textures_->Shutdown();

    geo_pool_.reset();
    geo_entries_.clear();
    geo_front_.Clear();
    scene_direct_ = {};
    color_rts_.clear();
    depth_rts_.clear();
    resolved_.clear();
    retired_rts_.clear();
    blit_pipelines_.clear();
    textures_.reset();
    list_.reset();
    upload_list_.reset();

    for (auto &f : frames_)
      f.pages.clear();

    for (auto &o : outputs_)
      o.reset();

    placeholder_textures_.clear();
    zero_buffer_.reset();
    depth_.reset();
    so_pipelines_.clear();
    so_buffer_.reset();
    so_readback_.reset();
    so_zero_.reset();
    timestamps_.reset();
    timestamp_readback_.reset();
    pass_ts_.reset();
    pass_readback_.reset();
    debug_ps_.reset();
    gfx_.reset();
  }

  bool Renderer::CompileRendererShader(const char *name, std::vector<uint8_t> &out)
  {
    const gfx::ShaderFormat format = gfx_->shader_format();
    const RendererShaderSource *rs = nullptr;

    for (const RendererShaderSource &s : kRendererShaderSources)
    {
      if (std::strcmp(s.name, name) == 0)
        rs = &s;
    }

    if (!rs)
    {
      REXLOG_ERROR("[sst-native] renderer shader '{}' doesn't exist", name);
      return false;
    }

#if defined(SST_PREBUILT_RENDERER_SPIRV)
    if (format == gfx::ShaderFormat::kSpirv)
    {
      for (const RendererShaderBlob &b : kRendererShaderSpirv)
      {
        if (std::strcmp(b.name, name) == 0)
        {
          out.assign(b.data, b.data + b.size);
          return true;
        }
      }

      REXLOG_ERROR("[sst-native] renderer shader '{}' wasn't precompiled into the build", name);
      return false;
    }
#endif

    const char *source = rs->source;
    const wchar_t *profile = rs->profile;
    dxc::Ref<IDxcCompiler3> compiler;

    if (FAILED(dxc::CreateInstance(format, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), compiler.put())))
      return false;

    // SPIR-V: the source picks its Vulkan bindings under __spirv__ (renderer_present.cpp); vertex shaders flip y like the translated ones
    std::vector<const wchar_t *> args = {L"-T", profile, L"-E", L"main", L"-Qstrip_debug"};

    if (format == gfx::ShaderFormat::kSpirv)
    {
      args.insert(args.end(), {L"-spirv", L"-fvk-use-dx-layout", L"-fspv-target-env=vulkan1.2"});

      if (profile[0] == L'v')
        args.push_back(pack::kDxcSpirvVsArg);
    }
    else
    {
      args.push_back(L"-Qstrip_reflect");
    }

    std::string errors;

    if (!dxc::Compile(compiler.get(), source, args.data(), uint32_t(args.size()), out, &errors))
    {
      REXLOG_ERROR("[sst-native] renderer shader ({}): {}", format == gfx::ShaderFormat::kSpirv ? "SPIR-V" : "DXIL", errors);
      return false;
    }

    return true;
  }

  Renderer::Upload Renderer::Allocate(size_t size, size_t alignment)
  {
    FrameResources &f = frames_[frame_res_];

    for (;;)
    {
      if (f.page < f.pages.size())
      {
        UploadPage &p = f.pages[f.page];
        const size_t start = (f.offset + alignment - 1) & ~(alignment - 1);

        if (start + size <= p.size)
        {
          f.offset = start + size;
          stats_.upload_bytes += size;
          return {p.cpu + start, p.gpu + start, p.buffer.get(), start};
        }

        ++f.page;
        f.offset = 0;
        continue;
      }

      if (f.alloc_failed)
        return {};

      UploadPage p;
      p.size = std::max(kUploadPageSize, (size + 0xFFFF) & ~size_t(0xFFFF));
      p.buffer = gfx_->CreateBuffer(p.size, gfx::HeapType::kUpload, D3D12_RESOURCE_STATE_GENERIC_READ);

      if (!p.buffer)
      {
        f.alloc_failed = true;
        REXLOG_WARN("[sst-native] could not make a {} MB upload page (out of memory?): this frame's remaining uploads are skipped", p.size >> 20);
        return {};
      }

      p.buffer->SetName("sst upload page");
      p.cpu = p.buffer->cpu;
      p.gpu = p.buffer->gpu;
      f.pages.push_back(std::move(p));
      f.page = f.pages.size() - 1;
      f.offset = 0;
    }
  }

  void Renderer::BeginFrame()
  {
    bool rescaled = false;

    {
      // VIDEO page settings; targets are re-made at a new size on next use. Internal resolution in the game frame's lines (720, or 1024 in 4:3): RESOLUTION, or windowed the picture's height
      const int window_lines = sst::window::RenderLines();
      // (VIDEO > THERMAL MODE RESOLUTION caps the lines while the phone is warm)
      const float lines = float(std::clamp(std::min(window_lines > 0 ? window_lines : sst::cvars::resolution.Get(), sst::perf::thermal::LinesCap()), 240, 4320)) / float(height_);
      // (VIDEO > THERMAL MODE RESOLUTION caps it while the phone is hot)
      const float scene_lines = lines * float(std::min(std::clamp(sst::cvars::render_scale.Get(), 25, 100), sst::perf::thermal::SceneScaleCap())) / 100.0f;

      // Width follows the display's shape (RESOLUTION is lines): 21:9 at 1080p renders 2520x1080. Narrower displays (16:10) keep the full 16:9 width
      const float wide = sst::cvars::native_wide_targets.Get() ? std::max(DisplayStretch(), 1.0f) : 1.0f;
      const Scale2 scale{lines * wide, lines}, scene{scene_lines * wide, scene_lines};

      // The stacked shadow map is a 3D texture: D3D12 caps those at 2048 texels
      // SHADOW QUALITY (sst_shadow_size), CHAR SHADOWS (sst_char_shadows: characters / NPCs) and COURT SHADOWS (sst_court_shadows: the rest). Size 0 (old settings) = 1024 without character shadows
      const int shadow_size = std::clamp(sst::cvars::shadow_size.Get(), 0, 2048);
      // SHADOWS (sst_shadow_quality): 0 off, 1 the players' / COM's only, 2 characters and NPCs, 3 those and the court's
      const int quality = std::clamp(sst::cvars::shadow_quality.Get(), 0, 3);
      const bool char_shadow = quality >= 1;
      const bool npc_shadows = quality >= 2;
      const bool court_shadows = quality >= 3;
      const int shadow = quality ? (shadow_size > 0 ? std::max(shadow_size, 128) : 1024) : 0;
      const float shadow_k = shadow ? float(shadow) / 1024.0f : 0.125f;

      if (char_shadows_off_ != !char_shadow || npc_shadows_off_ != !npc_shadows || court_shadows_off_ != !court_shadows)
      {
        char_shadows_off_ = !char_shadow;
        npc_shadows_off_ = !npc_shadows;
        court_shadows_off_ = !court_shadows;
        REXLOG_INFO("[sst-native] shadows {}: players / COM {}, NPCs {}, court {}", std::array<const char *, 4>{"OFF", "LOW", "MEDIUM", "HIGH"}[size_t(quality)], char_shadows_off_ ? "off" : "on",
                    npc_shadows_off_ ? "off" : "on", court_shadows_off_ ? "off (the court a little darker instead)" : "on");
      }
      const Scale2 shadow_scale{shadow_k, shadow_k};
      wide_x_ = wide;

      // The glow / bloom chain: the game's own size (x the display's stretch, so the blur keeps its shape), or the UI / final image's scale
      const Scale2 bloom = sst::cvars::native_bloom_guest_size.Get() ? Scale2{wide, 1.0f} : scale;

      if (bloom != bloom_scale_)
      {
        REXLOG_INFO("[sst-native] glow / bloom targets at {}x{} for 320x180", PxU(320, bloom.x), PxU(180, bloom.y));
        bloom_scale_ = bloom;
      }

      if (scale != scale_ || scene != scene_scale_ || shadow_scale != shadow_scale_ || shadows_off_ != (shadow == 0))
      {
        REXLOG_INFO("[sst-native] internal resolution {}x{}, 3D {}x{}, shadow map {}", PxU(width_, scale.x), PxU(height_, scale.y), PxU(width_, scene.x), PxU(height_, scene.y), shadow ? std::format("{0}x{0}", shadow) : "off");
        rescaled = true;
        scale_ = scale;
        scene_scale_ = scene;
        shadow_scale_ = shadow_scale;
        shadows_off_ = shadow == 0;
      }

      // Brightness 0-100 (50 = as rendered): the game's curve x^(1 / (0.9 + 0.006 b)) relative to its default b = 50 (its gamma ramp isn't emulated)
      const int b = std::clamp(sst::cvars::brightness.Get(), 0, 100);
      gamma_ = (0.9f + 0.006f * 50) / (0.9f + 0.006f * float(b));
      fps30_ = sst::cvars::fps_limit.Get() <= 30 || sst::perf::thermal::Thirty(); // (THERMAL MODE 30 FPS while hot)
      CheckReflections();
      const int aa_type = sst::cvars::aa_type.Get();
      const uint32_t msaa = aa_type == 2 ? uint32_t(std::clamp(sst::cvars::aa_level.Get(), 2, 8)) : 1;

      if (msaa != msaa_ || fxaa_ != (aa_type == 1) || bloom_off_ != !sst::cvars::bloom.Get())
        REXLOG_INFO("[sst-native] anti-aliasing {}, bloom {}, picture swap {} (a53)", aa_type == 1 ? std::string("FXAA") : msaa > 1 ? std::format("{}x MSAA", msaa)
                                                                                                                                    : std::string("off"),
                    sst::cvars::bloom.Get() ? "on" : "off", sst::cvars::native_present_swap.Get() ? "on" : "off");

      msaa_ = msaa;
      fxaa_ = aa_type == 1;
      bloom_off_ = !sst::cvars::bloom.Get();
      const int aspect = DisplayAspect();
      const float s = DisplayStretch();
      ui_fit_x_ = s > 1.0f ? 1.0f / s : 1.0f;

      // Narrower than 16:9 (16:10): with sst_ui_fit_tall the 2D layer keeps its proportions (fitted to the 16:9 box's height, renderer_draw.cpp FitUi), else it is stretched to full height (11% taller)
      ui_fit_y_ = s < 1.0f && sst::cvars::ui_fit_tall.Get() ? s : 1.0f;

      if (aspect != aspect_)
        REXLOG_INFO("[sst-native] aspect ratio {} ({:.4f}): UI fit {:.3f} x {:.3f}", sst::menu::video::kPhone ? "the screen's" : std::array<const char *, 5>{"4:3", "16:9", "16:10", "21:9", "32:9"}[aspect], DisplayStretch() * 16.0f / 9.0f, ui_fit_x_, ui_fit_y_);

      aspect_ = aspect;
    }

    {
      std::lock_guard lock(slot_mutex_);

      // A slot holding nothing still to be shown (not pinned, not the last shown, not waiting); else the oldest waiting frame (dropped)
      int pick = -1, oldest_waiting = -1;

      for (uint32_t i = 0; i < kOutputs; ++i)
      {
        const int s = int(i);

        // (and not the one shown before it: Metal's presenter paints the frames themselves, sst_metal_paint_direct)
        if (s == pinned_ || s == acquired_slot_ || s == prev_acquired_slot_ || s == latest_)
          continue;

        if (output_seq_[i] > acquired_seq_)
        {
          if (oldest_waiting < 0 || output_seq_[i] < output_seq_[oldest_waiting])
            oldest_waiting = s;

          continue;
        }

        pick = s;
        break;
      }

      if (pick < 0)
        pick = oldest_waiting >= 0 ? oldest_waiting : (latest_ + 1) % int(kOutputs);

      for (uint32_t n = 0; n < kOutputs && (pick == pinned_ || pick == acquired_slot_ || pick == prev_acquired_slot_); ++n)
        pick = (pick + 1) % int(kOutputs);

      target_ = uint32_t(pick);
      output_seq_[target_] = 0;

      if (output_scale_[target_] != scale_ || depth_scale_ != scale_ || (present_swap_wanted_ && output_format_[target_] != uint32_t(DXGI_FORMAT_R8G8B8A8_UNORM)))
        ApplyScale();
    }

    frame_res_ = uint32_t(submitted_ % kSlots);
    FrameResources &f = frames_[frame_res_];

    {
      const uint64_t t0 = Tick();
      gfx_->WaitFence(f.fence_value);
      prof_.ticks[kPhFenceWait] += Tick() - t0;
    }

    ReadGpuTime(frame_res_);
    constant_cache_.clear();
    bound_targets_ = 0;

    {
      const uint64_t done = gfx_->CompletedFence();

      std::erase_if(retired_rts_, [&](const auto &r)
                    { return r.first <= done; });
    }

    EvictPipelines();
    SwapOptimised();

    if (rescaled)
    {
      // New sizes: targets are re-made on next use. Free what the GPU is done with first, so old and new targets aren't all held at once (on iOS that peak can pass the memory limit)
      gfx_->WaitFence(gfx_->LastSubmitted());
      retired_rts_.clear();
      gfx_->FreeReleased();

      if (const std::string mem = gfx_->MemoryStats(); !mem.empty())
        REXLOG_INFO("[sst-native] GPU memory after the resize: {}", mem);
    }

    // decayed after the last submission
    geo_state_ = D3D12_RESOURCE_STATE_COMMON;

    if (geo_entries_.size() > 400000)
    {
      // forget old keys (data is re-stored on next use)
      geo_entries_.clear();
      geo_front_.Clear();
      ++geo_generation_;
      geo_offset_ = 0;
    }

    // Upload pages this slot didn't use last time: freed after 120 frames in a row of not needing them
    {
      const size_t used = f.pages.empty() ? 0 : f.page + 1;

      if (f.pages.size() > std::max<size_t>(used, 1))
      {
        if (++f.idle_frames >= 120)
        {
          f.pages.resize(std::max<size_t>(used, 1));
          f.idle_frames = 0;
        }
      }
      else
      {
        f.idle_frames = 0;
      }
    }

    CheckGpuFrameRuns(frame_res_); // (before its upload memory is reused)
    gpu_frame_dispatches_ = 0;
    gpu_outputs_prev_.swap(gpu_outputs_); // (last frame's, read where a draw reads last frame's morph output)
    gpu_outputs_.clear();
    gpu_decodes_.clear();
    RetireGpuStatic();
    f.page = 0;
    f.offset = 0;
    f.alloc_failed = false;

    {
      DrawLabels &labels = draw_labels_[(submitted_ + 1) % std::size(draw_labels_)];
      labels.frame = submitted_ + 1;
      labels.draws.clear();
      list_->Begin(frame_res_, "sst frame " + std::to_string(labels.frame));
      upload_open_ = upload_list_ && sst::cvars::native_upload_prepass.Get();

      if (upload_open_)
      {
        upload_list_->Begin(frame_res_, "sst uploads " + std::to_string(labels.frame));
        RunGpuProbe();
      }
    }

    if (timestamps_)
      list_->WriteTimestamp(*timestamps_, 2 * frame_res_);

    pass_marks_[frame_res_].clear();
    pass_pair_ = 0;
    scene_draws_last_ = scene_draws_frame_;
    scene_draws_frame_ = 0;
    in_scene_pass_ = false;
    in_shadow_pass_ = false;
    ++stats_.frames_counted;

    // Per-pass GPU timing on 1 frame in sst_native_pass_sample: on MoltenVK each timestamp is an extra blit pass and splits encoders
    pass_sample_frame_ = submitted_ % uint64_t(std::max(sst::cvars::native_pass_sample.Get(), 1)) == 0;

    // A frame with its draws timed counts only for those: the marks between draws would break up the passes' times
    draw_marks_[frame_res_].clear();
    draw_samples_used_[frame_res_] = 0;
    draw_sample_frame_ = pass_ts_ && sst::cvars::native_draw_sample.Get() > 0 && submitted_ % uint64_t(sst::cvars::native_draw_sample.Get()) == 7;
    pass_sample_frame_ = pass_sample_frame_ || draw_sample_frame_;
    MarkPass(0, 0, 0, 3);

    // (diagnostic, 1 frame in 32 for ~2 minutes: a frame-sized pass per render-target format on Metal; the end-of-frame half is in EndFrame)
    if (pass_sample_frame_ && outputs_[target_])
      list_->FormatProbe(uint32_t(outputs_[target_]->desc.Width), outputs_[target_]->desc.Height, false);

    list_->Barrier(*outputs_[target_], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list_->SetTargets(OutRtv(), kOutputDsv);

    bloom_small_seen_ = false;
    solid_vs_.clear();
    solid_seen_.fill(0);

    // Start each frame defined (the game clears explicitly too)
    static constexpr float kBlack[4] = {0, 0, 0, 1};
    list_->ClearRtv(OutRtv(), kBlack);
    list_->ClearDsv(kOutputDsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, last_depth_clear_, 0);

    if (capture_requested_ && EnsureCaptureResources())
    {
      capture_requested_ = false;
      capture_active_ = true;
      captured_.clear();
      so_used_ = 0;
      list_->CopyBuffer(*so_buffer_, kSoDataBytes, *so_zero_, 0, kSoCounterBytes);
      list_->Barrier(*so_buffer_, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);

      if (!capture_quiet_)
        REXLOG_INFO("[sst-native] capture: recording frame {}", submitted_ + 1);
    }

    textures_->BeginFrame(submitted_ + 1, gfx_->CompletedFence(), gfx_->LastSubmitted() + 1);
    list_->SetLayout(gfx::Layout::kDraw);
    const D3D12_RECT scissor = Scaled({0, 0, LONG(width_), LONG(height_)}, output_scale_[target_]);
    list_->SetScissor(scissor);
    recording_ = true;
  }

  void Renderer::AddTextureSnapshot(uint32_t begin, uint32_t end, const uint8_t *data)
  {
    if (textures_)
      textures_->AddSnapshot(begin, end, data);
  }

  void Renderer::AddTextureUnchanged(uint32_t base_page, uint64_t hash)
  {
    if (textures_)
      textures_->AddUnchanged(base_page, hash);
  }

  bool Renderer::WaitsAfter() const { return sst::cvars::native_gpu_one_ahead.Get() && sst::cvars::native_gpu_wait_after_submit.Get(); }

  // At most one frame queued ahead of the GPU: waits until it is done with the one before the last submitted
  void Renderer::WaitPreviousFrame()
  {
    if (!gfx_ || !sst::cvars::native_gpu_one_ahead.Get())
      return;

    const uint64_t t0 = Tick();
    const auto c0 = std::chrono::steady_clock::now();
    gfx_->WaitFence(frames_[(frame_res_ + kSlots - 1) % kSlots].fence_value);
    prof_.ticks[kPhFenceWait] += Tick() - t0;
    last_gpu_wait_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
    stats_.one_ahead_wait_ms += last_gpu_wait_ms_;
  }

  void Renderer::EndFrame()
  {
    PhaseClock clk(prof_, kPhSubmit);

    if (!recording_)
      BeginFrame();

    // --sst_native_check_late_writes: did a draw's index / vertex data change after it was issued (the console's GPU would have read it later)?
    for (const LateCheck &lc : late_checks_)
    {
      for (size_t r = 0; r < lc.ranges.size(); ++r)
      {
        const auto &g = lc.ranges[r];

        if (XXH3_64bits(g.ptr, g.size) == g.hash)
          continue;

        ++stats_.late_changed;

        if (g.index)
          ++stats_.late_changed_index;

        if (stats_.late_logged < 40)
        {
          ++stats_.late_logged;

          REXLOG_WARN("[sst-native] late write: {} data of draw (VS {:016X}, prim {}, count {}{}) changed after the draw was issued, before the frame ended ({} bytes at host {}, {} draws ago)",
                      g.index ? std::string("index") : std::format("vertex stream {}", lc.ranges[0].index ? r - 1 : r), lc.vs, lc.prim, lc.count, lc.morph ? ", reads morph output" : "", g.size, static_cast<const void *>(g.ptr), draw_seq_ - lc.draw);
        }
      }
    }

    stats_.late_checked += late_checks_.size();
    late_checks_.clear();
    FlushGeoCopies();

    MarkPass(0, 0, 0, 4);

    // (diagnostics, 1 frame in 32: the end-of-frame half of the format probe - see BeginFrame; Metal)
    if (pass_sample_frame_ && outputs_[target_])
      list_->FormatProbe(uint32_t(outputs_[target_]->desc.Width), outputs_[target_]->desc.Height, true);

    const auto t_targets = std::chrono::steady_clock::now();

    if (RenderTargetsEnabled())
      PresentRenderTargets();

    stats_.submit_targets_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_targets).count();
    list_->Barrier(*outputs_[target_], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const bool capturing = capture_active_;

    if (capturing)
    {
      list_->Barrier(*so_buffer_, D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list_->CopyBufferAll(*so_readback_, *so_buffer_);
      list_->Barrier(*so_buffer_, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      capture_active_ = false;
    }

    if (timestamps_)
    {
      list_->WriteTimestamp(*timestamps_, 2 * frame_res_ + 1);
      list_->ResolveTimestamps(*timestamps_, 2 * frame_res_, 2, *timestamp_readback_, 16 * frame_res_);
      timestamp_pending_[frame_res_] = true;

      if (pass_ts_ && !pass_marks_[frame_res_].empty())
      {
        std::vector<PassMark> &marks = pass_marks_[frame_res_];
        list_->WriteTimestamp(*pass_ts_, frame_res_ * kPassMarks + uint32_t(marks.size()));
        marks.push_back({0, 0, 0, 4}); // end (closes the last segment; not counted itself)
        list_->ResolveTimestamps(*pass_ts_, frame_res_ * kPassMarks, uint32_t(marks.size()), *pass_readback_, 8 * uint64_t(frame_res_) * kPassMarks);

        if (draw_samples_used_[frame_res_])
          list_->ResolveTimestamps(*draw_samples_, frame_res_ * kPassMarks, draw_samples_used_[frame_res_], *draw_samples_readback_, 8 * uint64_t(frame_res_) * kPassMarks);
      }
    }

    // At most one frame queued ahead of the GPU. Waiting here, before the submit, the GPU had nothing to do from the end of one frame until this thread had noticed it and handed over the next; after the submit the next frame is already there
    const bool wait_after = sst::cvars::native_gpu_wait_after_submit.Get();

    if (!wait_after)
      WaitPreviousFrame();

    const auto t_submit = std::chrono::steady_clock::now();
    list_->End();
    const auto t_ended = std::chrono::steady_clock::now();
    gfx::CommandList *uploads = nullptr;

    if (upload_open_)
    {
      GpuFlushDecodes();
      upload_list_->End();
      upload_open_ = false;

      // (none this frame: the empty list isn't submitted; its slot is reset when it is next begun)
      if ((textures_ && textures_->FrameUploadBytes()) || gpu_frame_dispatches_)
      {
        uploads = upload_list_.get();
        ++stats_.upload_prepass_frames;
      }
    }

    const auto t_queued = std::chrono::steady_clock::now();
    frames_[frame_res_].fence_value = gfx_->Submit(*list_, uploads);
    const auto t_done = std::chrono::steady_clock::now();
    stats_.submit_call_ms += std::chrono::duration<double, std::milli>(t_done - t_submit).count();
    stats_.submit_end_ms += std::chrono::duration<double, std::milli>(t_ended - t_submit).count();
    stats_.submit_uploads_ms += std::chrono::duration<double, std::milli>(t_queued - t_ended).count();

#if defined(_WIN32)
    if (sst::gpu::DumpDeviceRemoved())
      REXLOG_ERROR("[sst-native] the graphics device was lost at frame {} (see the [sst-gpu] lines above)", submitted_ + 1);
#endif

    ++submitted_;
    recording_ = false;
    memexport_ranges_.clear();

    if (capturing)
    {
      gfx_->WaitFence(gfx_->LastSubmitted());
      FinishCapture();
      captured_.clear();
    }

    Bisect().Poll();

    // F9 (or --sst_native_capture_frame) captures the next frame
    capture_quiet_ = sst::cvars::native_capture_frame.Get() == -1;

    if (DebugKeyPressed(0x78)) // F9
    {
      capture_requested_ = true;
      capture_quiet_ = false;
      CapturePickPoint(); // and lists the 3D scene draws around the mouse
    }
    else if (capture_quiet_ || (sst::cvars::native_capture_frame.Get() > 0 && submitted_ + 1 == uint64_t(sst::cvars::native_capture_frame.Get())))
    {
      capture_requested_ = true;
    }

    // Render-target trace: log the frame that just ended; F10 (or --sst_native_rt_trace) traces the next one
    if (rt_trace_.active)
    {
      TraceClosePass();
      REXLOG_INFO("[rt-trace] ---- frame {} ({} events) ----", rt_trace_.frame, rt_trace_.lines.size());

      for (const std::string &line : rt_trace_.lines)
        REXLOG_INFO("[rt-trace] {}", line);

      REXLOG_INFO("[rt-trace] ---- end of frame {} ----", rt_trace_.frame);
      rt_trace_.active = false;
      rt_trace_.lines.clear();
    }

    // (automatic: once a run, after this many frames of the 3D scene - half a minute into the first match)
    bool auto_trace = false;
    const bool had_scene = frame_had_scene_;

    if (frame_had_scene_)
    {
      frame_had_scene_ = false;
      auto_trace = sst::cvars::native_rt_trace_auto.Get() > 0 && ++scene_frames_ == uint64_t(sst::cvars::native_rt_trace_auto.Get());
    }

    // (After Burner's court, once per load, 20 s in: traces the resolve the heat shimmer samples and the draws around it, their depth state and target)
    if (had_scene && sst::court::IsAfterburner())
    {
      if (const uint32_t loads = sst::court::CourtLoads(); loads != afterburner_court_)
      {
        afterburner_court_ = loads;
        afterburner_frames_ = 0;
      }

      if (++afterburner_frames_ == 1200)
      {
        auto_trace = true;
        REXLOG_INFO("[rt-trace] automatic trace of the next frame (After Burner's court, 20 s in: its heat shimmer)");
      }
    }

    if (auto_trace && scene_frames_ == uint64_t(sst::cvars::native_rt_trace_auto.Get()))
      REXLOG_INFO("[rt-trace] automatic trace of the next frame ({} frames into the 3D scene; sst_native_rt_trace_auto)", scene_frames_);

    if (auto_trace || DebugKeyPressed(0x79) || (sst::cvars::native_rt_trace.Get() > 0 && submitted_ + 1 == uint64_t(sst::cvars::native_rt_trace.Get())))
    {
      rt_trace_.active = true;
      rt_trace_.frame = submitted_ + 1;
      rt_trace_.has_pass = false;
      rt_trace_.pass_index = 0;
      rt_trace_.lines.clear();
    }

    CollectMemexports(false);
    memexport_written_prev_.swap(memexport_written_);
    clip_occurrence_.clear();
    memexport_written_.clear();

    // Loading hold: the court's arrival (the first frame with many pipelines after a loading screen) opens kArrivalFrames; there a frame missing compiling pipelines isn't shown and the game waits in HoldForPipelines
    bool publish = true;

    // VIDEO > FPS LIMIT 30: a frame whose draws were left out (render_thread.cpp) isn't shown. Only while the game swaps at ~60 (under 25 ms apart); at its own 30 every frame is drawn
    const bool skipped = skip_frame_;
    {
      const auto now = std::chrono::steady_clock::now();
      const bool fast = fps30_swap_.time_since_epoch().count() != 0 && now - fps30_swap_ < std::chrono::milliseconds(25);
      fps30_swap_ = now;
      skip_frame_ = fps30_.load(std::memory_order_relaxed) && !skipped && fast;

      if (skipped)
      {
        publish = false;
        ++frames_fps30_skipped_;
      }
    }

    if (!skipped)
    {
      constexpr uint32_t kLoadingSet = 24, kLoadingFrames = 30;
      constexpr uint64_t kArrivalFrames = 900; // (15 s: the court intro and the first serve)
      const uint32_t used = frame_pipelines_used_, skips = frame_pipeline_skips_;
      frame_pipelines_used_ = frame_pipeline_skips_ = 0;
      frame_remade_wait_ms_ = 0;

      // (draws asking for a pipeline still compiling count too: a court arriving with most pipelines compiling is no loading screen)
      if (used + skips < kLoadingSet)
      {
        if (++hold_low_frames_ >= kLoadingFrames && !hold_loading_)
        {
          hold_loading_ = true;
          hold_spent_ms_.store(0, std::memory_order_relaxed);
        }
      }
      else
      {
        hold_low_frames_ = 0;

        if (hold_loading_)
        {
          hold_loading_ = false;
          hold_arrival_until_ = submitted_ + kArrivalFrames;
        }
      }

      if (pipeline_workers_)
        pipeline_workers_->SetQuiet(hold_loading_);

      const int64_t budget_ms = int64_t(std::clamp(sst::cvars::native_loading_hold_s.Get(), 0, 300)) * 1000;

      // (the loading screen itself isn't held - that froze its animation; only the court's arrival waits)
      if (skips && budget_ms && !hold_loading_ && submitted_ < hold_arrival_until_ && hold_spent_ms_.load(std::memory_order_relaxed) < budget_ms &&
          latest_seq_ > 0)
      {
        publish = false;
        ++frames_held_;

        if (!hold_game_.exchange(true, std::memory_order_acq_rel))
        {
          ++holds_;

          if (pipeline_workers_)
            pipeline_workers_->Burst();
        }
      }
      // A frame missing draws for a pipeline first asked for mid-match isn't shown either (at most 3 in a row): the last complete one stays up, the game isn't held
      else if (skips && !hold_loading_ && latest_seq_ > 0 && skip_hidden_run_ < 3)
      {
        publish = false;
        ++skip_hidden_run_;
        ++frames_skip_hidden_;
      }

      if (!skips)
        skip_hidden_run_ = 0;
    }

    if (publish)
    {
      std::lock_guard lock(slot_mutex_);
      latest_ = int(target_);
      output_seq_[target_] = ++latest_seq_;
    }

    frame_cv_.notify_all();

    // After submission, wait for the previous GPU frame before recording the next
    if (wait_after && !wait_deferred_)
      WaitPreviousFrame();

    // Frame pacing: wall time between Swaps
    const auto now = std::chrono::steady_clock::now();

    if (prof_.last_frame.time_since_epoch().count())
    {
      const double ms = std::chrono::duration<double, std::milli>(now - prof_.last_frame).count();
      prof_.frame_ms_sum += ms;
      prof_.frame_ms_max = std::max(prof_.frame_ms_max, ms);
      ++prof_.frames;

      if (ms > 17.5)
        ++prof_.over_60;

      if (ms > 20.0)
        ++prof_.over_20;

      if (ms > 34.0)
        ++prof_.over_30;
    }

    prof_.last_frame = now;
    CheckSlowFrame(submitted_);

    if (textures_)
      textures_->ClearSnapshots(); // their memory (the frame's arena) is recycled after this
  }

  Renderer::Renderer() = default;
  Renderer::~Renderer() = default;

  void Renderer::HoldForPipelines()
  {
    if (!hold_game_.load(std::memory_order_acquire))
      return;

    const auto t0 = std::chrono::steady_clock::now();
    const int64_t budget_ms = int64_t(std::clamp(sst::cvars::native_loading_hold_s.Get(), 0, 300)) * 1000;
    const int64_t spent = hold_spent_ms_.load(std::memory_order_relaxed);
    const int waiting = pipelines_outstanding_.load(std::memory_order_acquire);
    int64_t ms = 0;

    while (pipelines_outstanding_.load(std::memory_order_acquire) > 0 && spent + ms < budget_ms)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    }

    hold_spent_ms_.fetch_add(ms, std::memory_order_relaxed);
    hold_game_.store(false, std::memory_order_release);

    if (ms >= 100)
      REXLOG_INFO("[sst-native] loading hold: the game waited {} ms for {} pipelines to compile ({} ms this court so far{})", ms, waiting, spent + ms,
                  spent + ms >= budget_ms ? ", the limit: going on" : "");
  }

  void Renderer::LogStats(uint64_t frame)
  {
    auto &s = stats_;
    LogProfile();

    if (pipeline_workers_)
    {
      REXLOG_INFO("[sst-native]   pipelines: {} ready ({} from the pipeline cache), {} compiling, {:.1f} ms of background work this period, draws skipped while compiling {}, UI-like pipelines built at once {} ({:.1f} ms), cache file {} KB; loading holds so far {} ({} frames not shown; {} mid-match frames with a draw missing kept off screen; FPS LIMIT 30: {} frames left undrawn); freed earlier and asked for again {} ({} ready within the wait){}",
                  s.pipelines_created, s.pipelines_from_cache, pending_pipelines_.size(), s.pipeline_ms, s.skip_pipeline_pending, s.pipelines_urgent, s.pipeline_urgent_ms, pipeline_workers_->saved_bytes >> 10,
                  holds_, frames_held_, frames_skip_hidden_, frames_fps30_skipped_, s.pipelines_remade, s.pipelines_remade_in_time, hold_loading_ ? " - on a loading screen" : submitted_ < hold_arrival_until_ ? " - a court just came on"
                                                                                                                                                                                                                : "");

      pipeline_workers_->SaveInBackground();

      if (pipeline_workers_->halves)
      {
        REXLOG_INFO("[sst-native]   {}; {} pipelines linked in this period ({:.2f} ms avg, {:.2f} max), {} replaced by optimised ones so far", pipeline_workers_->Progress(), links_, links_ ? link_ms_ / double(links_) : 0.0, link_max_ms_, pipelines_optimised_);
        links_ = 0;
        link_ms_ = link_max_ms_ = 0;
      }

      // What the workers finished this period (picked up by a draw or not), and where the driver's time went
      const auto [built, built_ms, built_max] = pipeline_workers_->TakeBuilt();

      if (built || !pending_pipelines_.empty())
        REXLOG_INFO("[sst-native]   compile workers: {} threads, {} built this period ({:.0f} ms avg, {:.0f} ms max), {} queued; driver: {}",
                    pipeline_workers_->workers.size(), built, built ? built_ms / built : 0.0, built_max, pipeline_workers_->Queued(), gfx_->CompileStats());
    }

    if (textures_)
      REXLOG_INFO("[sst-native] {}; draws with textures {} (placeholders {}, shadow map stand-ins {}); scissored draws {}; frames with uploads ahead of the drawing {}", textures_->StatusLine(), s.textured_draws, s.texture_placeholders, s.shadow_placeholders, s.scissored_draws, s.upload_prepass_frames);

    if (const std::string mem = gfx_->MemoryStats(); !mem.empty())
      REXLOG_INFO("[sst-native] GPU memory: {}", mem);

    // (CPU time by thread, every 6th period, ~1 minute: heat / battery)
    if (static int s_cpu_periods = 0; s_cpu_periods++ % 6 == 0)
    {
      if (const std::string cpu = sst::perf::ThreadCpuSummary(); !cpu.empty())
        REXLOG_INFO("[sst-cpu] {}", cpu);
    }

    // (what the game uses of the guest arena, every 4th period)
    if (static int s_heap_periods = 0; s_heap_periods++ % 4 == 0)
    {
      if (const std::string heaps = sst::debug::GuestHeapSummary(); !heaps.empty())
        REXLOG_INFO("[sst-native] {}", heaps);
    }

    REXLOG_INFO("[sst-native] frame {}: {} draws, {} drawn ({} depth-only); skipped: shader {} pending {} fetch {} prim {} rt {} pipeline {} data {} cull {} memexport-target {} texture-wait {}; {} clears; pipelines {} ({} failed); shaders rebuilt from objects {}; upload {:.1f} MB; resolves {}; vertex buffers from draw-time copies {}",
                frame, s.draws, s.drawn, s.depth_only, s.skip_shader, s.skip_pending, s.skip_decl, s.skip_prim, s.skip_rt, s.skip_pipeline, s.skip_data, s.skip_cull, s.skip_memexport, s.skip_texture_wait, s.clears, s.pipelines_created, s.pipelines_failed, s.shaders_from_objects, double(s.upload_bytes) / (1 << 20), s.resolves, s.vertex_copies_used);

    if (s.measured_draws || s.measured_cached || s.measured_known_3d)
      REXLOG_INFO("[sst-native] ui fit: {} draws measured on the CPU ({} 3D, stopped after the probe; {} big batches sampled), {} answered from earlier measurements, {} known 3D by their shader", s.measured_draws, s.measured_3d_early, s.measured_sampled, s.measured_cached, s.measured_known_3d);

    // (the vertex shaders doing the most vertices in the 3D scene and the shadow maps, per frame)
    for (int which = 0; which < 2; ++which)
    {
      const auto &m = which ? s.shadow_vs : s.scene_vs;

      if (m.empty() || !frame)
        continue;

      std::vector<std::pair<uint64_t, Stats::VsLoad>> v(m.begin(), m.end());
      std::sort(v.begin(), v.end(), [](const auto &a, const auto &b)
                { return a.second.vertices > b.second.vertices; });
      uint64_t total = 0, draws = 0;

      for (const auto &[h, l] : v)
      {
        total += l.vertices;
        draws += l.draws;
      }

      const double frames = double(std::max<uint64_t>(s.frames_counted, 1));
      std::string top;

      // (the 4 heaviest ones' Xbox shaders saved once to cache/top_shaders/<hash>.bin, to inspect their translated code)
      if (shaders_)
      {
        for (size_t i = 0; i < v.size() && i < 4; ++i)
        {
          const ShaderEntry *e = v[i].second.entry;

          if (!e || e->container.empty() || !top_shaders_saved_.insert(v[i].first).second)
            continue;

          std::error_code ec;
          const auto dir = shaders_->cache_root() / "top_shaders";
          std::filesystem::create_directories(dir, ec);
          std::ofstream(dir / std::format("{:016X}.bin", v[i].first), std::ios::binary).write(reinterpret_cast<const char *>(e->container.data()), std::streamsize(e->container.size()));
        }
      }

      for (size_t i = 0; i < v.size() && i < 12; ++i)
        top += std::format(" {:016X} {:.0f}k in {:.0f} ({:.0f}%);", v[i].first, double(v[i].second.vertices) / frames / 1000.0, double(v[i].second.draws) / frames, 100.0 * double(v[i].second.vertices) / double(std::max<uint64_t>(total, 1)));

      REXLOG_INFO("[sst-native]   {} vertices per frame: {:.0f}k in {:.0f} draws, {} vertex shaders; most (vertices in draws):{}", which ? "shadow maps'" : "3D scene's", double(total) / frames / 1000.0, double(draws) / frames, v.size(), top);
    }

    // (the same by model file: characters' / the court's / the ball's .gog, skinned or not)
    for (int which = 0; which < 2; ++which)
    {
      const auto &m = which ? s.shadow_models : s.scene_models;

      if (m.empty() || !frame)
        continue;

      std::vector<std::pair<uint32_t, Stats::ModelLoad>> v(m.begin(), m.end());
      std::sort(v.begin(), v.end(), [](const auto &a, const auto &b)
                { return a.second.vertices > b.second.vertices; });
      uint64_t verts = 0, indices = 0, draws = 0;

      for (const auto &[k, l] : v)
      {
        verts += l.vertices;
        indices += l.indices;
        draws += l.draws;
      }

      const double frames = double(std::max<uint64_t>(s.frames_counted, 1));
      std::string top;

      for (size_t i = 0; i < v.size() && i < 16; ++i)
      {
        const uint32_t id = v[i].first >> 1;
        const Stats::ModelLoad &l = v[i].second;
        top += std::format(" {}{}: {:.1f}k vertices, {:.0f}k triangles, {:.0f} draws ({:.0f}%);", id < model_names_.size() ? model_names_[id] : std::string("?"), v[i].first & 1 ? " (skinned)" : "",
                           double(l.vertices) / frames / 1000.0, double(l.indices) / frames / 3000.0, double(l.draws) / frames, 100.0 * double(l.vertices) / double(std::max<uint64_t>(verts, 1)));
      }

      REXLOG_INFO("[sst-native]   {} by model file, per frame: {:.0f}k vertices, {:.0f}k triangles, {:.0f} draws; most:{}", which ? "shadow maps" : "3D scene", double(verts) / frames / 1000.0, double(indices) / frames / 3000.0, double(draws) / frames, top);
    }

    // MODEL DETAIL / weld (model_lod.h)
    if (s.lod_jobs || s.lod_draws)
    {
      const double frames = double(std::max<uint64_t>(s.frames_counted, 1));
      REXLOG_INFO("[sst-native]   model detail {} (weld {}): {:.0f} draws a frame with lighter indices, {:.1f}k -> {:.1f}k triangles a frame; builds {} asked, {} done ({} not worth it, {:.1f} ms on the builder thread), {} kept",
                  sst::cvars::model_detail.Get() <= 0 ? "LOW" : sst::cvars::model_detail.Get() == 1 ? "MEDIUM"
                                                                                                    : "HIGH",
                  sst::cvars::native_weld.Get() ? "on" : "off", double(s.lod_draws) / frames,
                  double(s.lod_triangles_before) / frames / 1000.0, double(s.lod_triangles_after) / frames / 1000.0, s.lod_jobs, s.lod_built, s.lod_useless, s.lod_build_ms, lod_entries_.size());
      REXLOG_INFO("[sst-native]   model detail: simplified a frame - court {:.0f} draws, people / scenery animated {:.0f} ({:.0f} of them from files not seen loaded), characters {:.0f}; "
                  "kept whole (welded only, sst_model_lod_opaque_only): {:.0f} alpha-tested, {:.0f} blended, {:.0f} other draws without depth writes / test, {:.0f} with a depth bias",
                  double(s.lod_simplified[0]) / frames, double(s.lod_simplified[1]) / frames, double(s.lod_unknown_files) / frames, double(s.lod_simplified[2]) / frames,
                  double(s.lod_kept[0]) / frames, double(s.lod_kept[1]) / frames, double(s.lod_kept[2]) / frames, double(s.lod_kept[3]) / frames);
    }

    std::string prims;

    for (auto &[p, n] : s.prims)
      prims += std::format(" {:X}:{}", p, n);

    std::string clears;

    for (auto &[f, n] : s.clear_flags)
      clears += std::format(" {:X}:{}", f, n);

    REXLOG_INFO("[sst-native]   prims{} | clear flags{}", prims, clears);
    const MemexportStats &m = memexport_stats_;

    REXLOG_INFO("[sst-native]   memexport: {} draws, {} run ({} in the background, render thread waited {} times), constants: {} files uploaded, {} reused", s.memexport_draws, s.memexport_run, s.memexport_async, s.memexport_waits, s.constants_uploaded, s.constants_reused);
    REXLOG_INFO("[sst-native]   render targets: {} host targets made, resolves {} done / {} skipped / {} halves merged into the other half's copy, rectangle lists {}, frames shown from the front-buffer resolve {} ({} of them from the frame's target, its copy not made, {} of those without the copy to the screen's image either; copies run late {}); clears after resolves: {} deferred, {} dropped (cleared again first), {} merged into a whole clear, {} run; render passes not loading their target (whole copies) {}; glow layer depth from the scene {}, heat shimmer draws depth-tested {}; copies of one value: {} cleared instead, {} not needed (held it already), {} clears of it skipped; 3D scene sampled in place of its copy {} times ({} handed its texture over, {} copied after all)",
                s.host_rts, s.resolves_done, s.resolves_skipped, s.resolves_merged, s.rects_converted, s.presented_from_resolve, s.front_copies_skipped, s.present_swaps, s.front_copies_run_late, s.rect_clears_deferred, s.rect_clears_dropped, s.rect_clears_merged, s.rect_clears_run, list_ ? list_->DiscardedLoads() : 0, s.glow_depth_fills, s.shimmer_occluded,
                s.uniform_copies, s.uniform_copies_skipped, s.uniform_clears_skipped, s.scene_direct, s.scene_direct_swaps, s.scene_direct_copies);
    REXLOG_INFO("[sst-native]   shadow map casters: {} characters / NPCs (skinned), {} court and scenery; {} left out (CHAR SHADOWS / COURT SHADOWS off), {} kept as mission objects / Planet Superstar's, {} trees' rigid pieces (OutRun / Monkey Ball, MEDIUM), {} rackets (the characters' unskinned parts); court draws darkened (COURT SHADOWS off) {}", s.shadow_char_draws, s.shadow_court_draws, s.shadow_left_out, s.shadow_mission_objects, s.shadow_rigid_left, s.shadow_rackets, s.court_darkened);

    // The casters left out before they reach the renderer, and the game thread's time in the engine's object draws
    {
      const std::string report = shadow_skip::TakeReport();
      size_t at = 0;

      while (at < report.size())
      {
        const size_t end = std::min(report.find('\n', at), report.size());
        REXLOG_INFO("{}", report.substr(at, end - at));
        at = end + 1;
      }
    }

    // The superstar transformation's backdrop (renderer_backdrop.cpp)
    if (backdrop_checked_)
      REXLOG_INFO("[sst-native]   superstar backdrop: {} draws checked in the cutscene ({:.2f} ms of the render thread), {} scaled up to cover the screen", backdrop_checked_, backdrop_ms_, backdrop_scaled_);

    backdrop_checked_ = backdrop_scaled_ = 0;
    backdrop_ms_ = 0;

    REXLOG_INFO("[sst-native]   geometry cache: vertex hits {}, index hits {} ({} trusted without re-hashing, {} of them across frames by the write watch; {} watch arms, {} false alarms{}), stored {} ({:.1f} MB; {} left for a later frame), dynamic (decoded each time) {}, flushes {}; {} keys, {:.0f} of {} MB used",
                s.geo_vertex_hits, s.geo_index_hits, s.geo_trusted, s.geo_watch_trusted, s.geo_watch_arms, s.geo_watch_false, geo_watch_off_ ? "; watch OFF" : "", s.geo_stores, double(s.geo_store_bytes) / (1 << 20), s.geo_store_later, s.geo_dynamic, s.geo_flushes, geo_entries_.size(), double(geo_offset_) / (1 << 20), geo_pool_size_ >> 20);

    {
      const double frames = double(std::max<uint64_t>(1, frame - last_stats_frame_));
      REXLOG_INFO("[sst-native]   vertex phase (this period): geometry hashing {:.1f} ms for {:.1f} MB, decoding {:.1f} ms; vertices decoded ({} big draws split across threads; {} draws / {} vertices of morph output reused from earlier in the frame): morph output {}, dynamic {}, cache misses {}, not cacheable (user memory / rectangles / cache off) {}, computed fetch {}; {} of them by the float fast path; {} left out (not used by the lighter models), {} morph draws decoded whole; {} draws with flat materials (REFLECTIONS); blend shapes' inputs: {} known, {} hashed, {} changes",
                  s.vtx_hash_ms, double(s.vtx_hash_bytes) / (1 << 20), s.vtx_decode_ms, s.vtx_parallel_draws, s.vtx_morph_reused, s.vtx_morph_reused_vertices, s.vtx_decoded_morph, s.vtx_decoded_dynamic, s.vtx_decoded_miss, s.vtx_decoded_uncacheable, s.vtx_decoded_computed, s.vtx_decoded_fast, s.vtx_decoded_left_out, s.vtx_morph_whole, s.flat_draws, source_contents_.size(), s.morph_source_hashes, s.morph_source_changes);

      // (the submit phase: how much is the driver turning the frame into Metal, how much our own work)
      const std::string driver = gfx_->SubmitStats();
      REXLOG_INFO("[sst-native]   frame end (per frame): waiting for the GPU to finish the previous frame {:.2f} ms (sst_native_gpu_one_ahead, {} the submit), render targets {:.2f} ms, driver submit {:.2f} ms (ending the command list {:.2f}, upload list and GPU decodes {:.2f}, the submit {:.2f}){}{}", s.one_ahead_wait_ms / frames, sst::cvars::native_gpu_wait_after_submit.Get() ? "after" : "before", s.submit_targets_ms / frames, s.submit_call_ms / frames, s.submit_end_ms / frames, s.submit_uploads_ms / frames, (s.submit_call_ms - s.submit_end_ms - s.submit_uploads_ms) / frames, driver.empty() ? "" : "; driver (per call): ", driver);

      // (on Metal, each pass / copy's GPU time from its own stage timestamps: the per-pass marks above smear passes together on a tile-based GPU)
      if (const std::string enc = gfx_->EncoderStats(); !enc.empty())
        REXLOG_INFO("[sst-native] perf: GPU by encoder (per frame): {}", enc);
    }

    REXLOG_INFO("[sst-native]   memexport: {} draws, {} on the GPU only ({} kept on the CPU too: a draw read past their output), {} run on the CPU ({:.2f} ms total, {:.3f} ms/frame), {} cached ({} output writes no longer undoing morph reuse), {} not run; totals: {} vertices, {} elements, bad address {}, bad format {}, out of range {}, fetch out of bounds {}, malformed {}, per-vertex {}",
                s.memexport_draws, s.memexport_gpu_only, s.memexport_cpu_for_partial, s.memexport_run, s.memexport_ms, s.memexport_ms / double(std::max<uint64_t>(1, frame - last_stats_frame_)), s.memexport_cached, s.memexport_skips_kept_morph, s.memexport_failed, m.vertices, m.elements, m.bad_address, m.bad_format, m.out_of_range, m.fetch_oob, m.malformed, m.per_vertex_draws);

    if (!memexport_costs_.empty())
    {
      std::vector<std::pair<uint64_t, MemexportShaderCost>> costs(memexport_costs_.begin(), memexport_costs_.end());

      std::sort(costs.begin(), costs.end(), [](const auto &a, const auto &b)
                { return a.second.ms > b.second.ms; });

      std::string text;

      for (size_t i = 0; i < costs.size() && i < 6; ++i)
      {
        const MemexportShaderCost &c = costs[i].second;
        text += std::format(" {:016X}: {:.1f} ms, {} runs ({} cached), {:.0f} ns/vertex, {} on the GPU only ({} vertices);", costs[i].first, c.ms, c.runs, c.cached, c.vertices ? 1e6 * c.ms / double(c.vertices) : 0.0, c.gpu, c.vertices_gpu);
      }

      if (memexport_)
      {
        const uint64_t runs = memexport_->blend_runs.load(), wrong = memexport_->blend_mismatches.load();
        text += wrong ? std::format(" blend shapes: DIFFERED from the interpreter in {} comparisons, turned off", wrong) : std::format(" blend shapes run directly: {} so far, all comparisons equal", runs);
      }

      REXLOG_INFO("[sst-native]   memexport by shader:{}", text);
      memexport_costs_.clear();
    }

    if (const std::string check = GpuMemexportCheckText(); !check.empty())
      REXLOG_INFO("[sst-native]   memexport GPU check: {}", check);

    if (s.fetch_remapped)
      REXLOG_INFO("[sst-native]   draws whose inputs sat in other fetch slots (matched by register): {}", s.fetch_remapped);

    if (s.computed_fetch_draws)
      REXLOG_INFO("[sst-native]   draws fetching with a computed index (CPU-resolved): {}", s.computed_fetch_draws);

    if (s.shader_rebinds)
      REXLOG_INFO("[sst-native]   shader objects reused for a different shader: {}", s.shader_rebinds);

    REXLOG_INFO("[sst-native]   morph checks: {} draws with implausible output; consumers {} (reading past the output {}, stale {}, implausible inputs {}); jump checks {}, draws with jumping vertices {}; output changed before use {}; last frame's output read: {} from its GPU output, {} the CPU's (guest memory), {} not decodable on the GPU (CPU too from the next frame)",
                s.memexport_bad_outputs, s.morph_consumers, s.morph_consumer_overrun, s.morph_consumer_stale, s.morph_consumer_bad, s.morph_jump_checks, s.morph_jump_draws, s.morph_modified, s.morph_prev_gpu, s.morph_prev_cpu, s.morph_prev_gpu_failed);

    if (morph_history_.size() > 4096)
      morph_history_.clear();

    last_stats_frame_ = frame;

    if (sst::cvars::native_check_late_writes.Get())
      REXLOG_INFO("[sst-native]   late writes: {} draws checked, {} data ranges changed after the draw ({} of them index data)", s.late_checked, s.late_changed, s.late_changed_index);

    if (sst::cvars::native_check_vs.Get() || sst::cvars::native_check_vs_all.Get())
    {
      REXLOG_INFO("[sst-native]   VS check: {} on-screen jump checks, {} draws with a vertex jumping alone", s.check_jump_checks, s.check_jump_draws);

      std::vector<const CheckEntry *> sometimes;

      for (const auto &[k, e] : check_entries_)
      {
        if (e.flagged && e.flagged < e.checked)
          sometimes.push_back(&e);
      }

      std::sort(sometimes.begin(), sometimes.end(), [](auto *a, auto *b)
                { return a->flagged > b->flagged; });

      REXLOG_INFO("[sst-native]   VS check: {} draws run on the CPU, {} with far-out vertices; {} shader/buffer pairs only sometimes far out:", s.check_draws, s.check_flagged, sometimes.size());

      for (size_t i = 0; i < sometimes.size() && i < 12; ++i)
        REXLOG_INFO("[sst-native]     VS {:016X} buffer {:08X} prim {}{}: {} of {} draws", sometimes[i]->vs, sometimes[i]->stream, sometimes[i]->prim, sometimes[i]->morph ? " (morph output)" : "", sometimes[i]->flagged, sometimes[i]->checked);

      check_entries_.clear();
    }

    std::vector<std::pair<uint64_t, uint64_t>> rts(s.render_targets.begin(), s.render_targets.end());

    std::sort(rts.begin(), rts.end(), [](auto &a, auto &b)
              { return a.second > b.second; });

    std::string rt_text;

    for (size_t i = 0; i < rts.size() && i < 6; ++i)
    {
      const uint32_t size = uint32_t(rts[i].first);
      rt_text += std::format(" {:08X}[{:08X} ~{}x{}]:{}", uint32_t(rts[i].first >> 32), size, (size >> 18) + 1, ((size >> 3) & 0x7FFF) + 1, rts[i].second);
    }

    REXLOG_INFO("[sst-native]   render target 0 (object[size word]:draws){}", rt_text);

    // Per-interval counters
    const uint64_t created = s.pipelines_created, failed = s.pipelines_failed, from_cache = s.pipelines_from_cache;
    const uint64_t logged = s.skip_shader_logged, clear_logged = s.clear_logged, sample_logged = s.sample_logged, bad_logged = s.memexport_bad_logged, consumer_bad_logged = s.morph_consumer_bad_logged, check_logged = s.check_logged, jump_logged = s.morph_jump_logged, modified_logged = s.morph_modified_logged, check_jump_logged = s.check_jump_logged, late_logged = s.late_logged, rebinds_logged = s.shader_rebinds_logged;
    s = Stats{};
    s.clear_logged = clear_logged;
    s.sample_logged = sample_logged;
    s.memexport_bad_logged = bad_logged;
    s.check_logged = check_logged;
    s.morph_jump_logged = jump_logged;
    s.morph_modified_logged = modified_logged;
    s.check_jump_logged = check_jump_logged;
    s.late_logged = late_logged;
    s.shader_rebinds_logged = rebinds_logged;
    s.morph_consumer_bad_logged = consumer_bad_logged;
    s.pipelines_created = created;
    s.pipelines_failed = failed;
    s.pipelines_from_cache = from_cache;
    s.skip_shader_logged = logged;
  }
}