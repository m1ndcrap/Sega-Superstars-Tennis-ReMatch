// Native renderer: startup / shutdown and the D3D hooks. Each hook makes a Command: captured with its guest memory and queued for the render thread, or run right away without one.

#include "gpu/native/native.h"

#include "gpu/native/capture.h"
#if defined(_WIN32)
#include "gpu/native/gfx/d3d12/d3d12_gfx.h"
#endif
#include "gpu/native/hitch_profiler.h"
#include "gpu/native/present_hook.h"
#include "gpu/native/shadow_skip.h"
#include "gpu/native/write_watch.h"
#include "game/heap_frees.h"
#include "perf/cpu_waits.h"
#include "menu/graphics_menu.h"
#include "menu/video_settings.h"

#include <cmath>
#include <format>
#include "platform/cvars.h"
#include <rex/platform/file.h>
#include "platform/paths.h"
#include <rex/logging/log_category.h>
#include "gpu/frame_source.h"
#include "platform/guest_space.h"
#if defined(_WIN32)
#include "gpu/xenos/host/d3d12/d3d12_provider.h"
#endif
#if SST_HAS_VULKAN_RENDERER
#include "gpu/xenos/host/vulkan/vulkan_provider.h"

#include "gpu/native/gfx/vulkan/vulkan_gfx.h"
#endif
#if SST_HAS_METAL
#include "gpu/native/gfx/metal/metal_gfx.h"
#endif

#if defined(_WIN32)
#include <dxgi1_4.h>
#include <wrl/client.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__ANDROID__)
#include "platform/android_app.h"
#endif

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>

SST_CVAR_DECLARE(int32_t, aspect);

SST_CVAR(std::string, gpu_api, "d3d12", "Graphics API: d3d12 or vulkan on Windows; on macOS anything but vulkan means Metal where the renderer can run on it (Apple silicon, macOS 15), vulkan = MoltenVK (read at startup by the sst graphics driver)", rex::kRequiresRestart);
SST_CVAR(int32_t, native_log_every, 600, "Native renderer: print a status line every N frames (0 = never)");
SST_CVAR(bool, native_log_details, false, "With sst_native_log_every: the long statistics too (vertices by shader and model file, caches, memexport, render targets, the game thread's copies), for performance work");
SST_CVAR(bool, native_save_light_shaders, false, "Phones: also save the shaders the game compiles for its lights (sst_native_generic_shaders draws those materials without them) to cache/containers. The build reads every shader it needs from the game's files, so this is only for comparing the two");
SST_CVAR(bool, native_generic_shaders, true, "Phones (no shader compiler): when the game compiles a shader for its lights that isn't in the shader pack, keep it on the material's generic shader from the model file instead of leaving the draw out");
SST_CVAR(bool, native_game_thread_priority, true, "Native renderer: raise the game's rendering thread (the one calling Swap) to above-normal priority, so background work (morphs, shader / pipeline compiles) never delays its frame");
SST_CVAR(bool, native_write_watch, true, "Native renderer: watch the game's writes to vertex buffers that many 3D draws read, so an unchanged buffer's copy is reused without comparing it (false = compare every time)");
SST_CVAR(bool, native_draw_copies, true, "Native renderer: copy the textures / vertex data of UI draws when the game issues them, for the render thread (false = the render thread reads guest memory as it is when it gets to the draw; for testing)");
SST_CVAR(bool, native_render_thread, true, "Native renderer: record and submit the game's draws on a separate render thread (the game thread only snapshots each call's state). false = do all renderer work on the game thread, as before");

SST_CVAR_DECLARE(bool, shadow_skip_d3d);

namespace sst::native
{
  using namespace capture;

#if defined(_WIN32)
  using rex::gpu::d3d12::D3D12Provider;
#endif

  namespace
  {
    // VIDEO > ASPECT RATIO (sst_aspect: 4:3, 16:9, 16:10, 21:9, 32:9)
    void DisplayAspectThunk(void *, uint32_t *x, uint32_t *y)
    {
      static constexpr uint32_t kAspectXY[5][2] = {{4, 3}, {16, 9}, {16, 10}, {21, 9}, {32, 9}};

      // 4:3 is the game's own mode, from startup; picked later it waits for a restart
      int aspect = std::clamp(sst::cvars::aspect.Get(), 0, 4);

      if (sst::menu::NativeFourThree())
        aspect = 0;
      else if (aspect == 0)
        aspect = 1;

      // Phones: the screen's own shape (e.g. 19.5:9), in thousandths
      if constexpr (sst::menu::video::kPhone)
      {
        *x = uint32_t(std::lround(sst::menu::video::AspectValue(aspect) * 1000.0f));
        *y = 1000;
        return;
      }

      *x = kAspectXY[aspect][0];
      *y = kAspectXY[aspect][1];
    }

    // The frame for the graphics driver contains an ID3D12Resource, a VkImage handle or an id<MTLTexture> (see gpu/frame_source.h)
    bool g_vulkan = false;
    bool g_metal = false; // (iOS: the driver's Metal provider - the renderer on its device and queue)

    void *AcquireThunk(void *user, uint32_t *slot, uint32_t *width, uint32_t *height)
    {
      gfx::Texture *output = static_cast<Renderer *>(user)->Acquire(slot, width, height);

      if (!output)
        return nullptr;

#if SST_HAS_METAL
      if (g_metal)
        return gfx::metal::NativeTexture(*output);
#endif
#if SST_HAS_VULKAN_RENDERER
      if (g_vulkan)
        return reinterpret_cast<void *>(uintptr_t(gfx::vulkan::NativeImage(*output)));
#endif
#if defined(_WIN32)
      return gfx::d3d12::NativeResource(*output);
#else
      return nullptr;
#endif
    }

    uint32_t FormatThunk(void *user, uint32_t slot) { return static_cast<Renderer *>(user)->OutputFormat(slot); }

    void ReleaseThunk(void *user, uint32_t slot)
    {
      static_cast<Renderer *>(user)->Release(slot);
    }

    // First boot: the VIDEO page's quality preset from the GPU's memory
#if defined(_WIN32)
    void ReportGpu(const D3D12Provider &provider)
    {
      DXGI_ADAPTER_DESC1 desc = {};
      Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;

      if (!provider.GetDXGIFactory() || FAILED(provider.GetDXGIFactory()->QueryInterface(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(provider.GetDevice()->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) || FAILED(adapter->GetDesc1(&desc)))
        return;

      char name[128] = {};
      WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
      sst::menu::OnGpuDetected(uint64_t(desc.DedicatedVideoMemory) >> 20, name);
    }
#endif

#if SST_HAS_METAL
    // renderer.txt in the app's Documents folder contains words that change shader / texture settings without a config edit
    void ReadRendererTxt()
    {
      std::ifstream f(sst::paths::DataDir() / "renderer.txt");
      std::string word;

      while (f >> word)
      {
        std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c)
                       { return char(std::tolower(c)); });

        if (word == "vulkan" || word == "metal")
        {
          REXLOG_INFO("[sst-native] renderer.txt: \"{}\" no longer picks a graphics API - iOS draws with Metal only; on macOS it's sst.gpu_api", word);
        }
        else if (word == "precise" || word == "relaxed")
        {
          sst::cvars::Set("sst_metal_game_math", word);
          REXLOG_INFO("[sst-native] renderer.txt asks for {} shader math", word);
        }
        else if (word == "fast" || word == "accurate")
        {
          sst::cvars::Set("sst_ios_shader_quality", word);
          REXLOG_INFO("[sst-native] renderer.txt asks for {} shaders", word);
        }
        else if (word == "lossless" || word == "lossy")
        {
          sst::cvars::Set("sst_metal_lossy_textures", word == "lossy" ? "true" : "false");
          REXLOG_INFO("[sst-native] renderer.txt asks for {} textures", word);
        }
        else if (word == "dynamic")
        {
          sst::cvars::Set("sst_metal_constant_dynamic", "true");
          REXLOG_INFO("[sst-native] renderer.txt asks for constant-space reads at computed offsets too");
        }
        else if (word == "varyings" || word == "trim")
        {
          sst::cvars::Set("sst_metal_trim_varyings", word == "trim" ? "true" : "false");
          REXLOG_INFO("[sst-native] renderer.txt asks for {}", word == "trim" ? "vertex outputs trimmed to what the pixel shader reads" : "every vertex output written");
        }
        else if (word == "device" || word == "constant")
        {
          sst::cvars::Set("sst_metal_constant_space", word == "constant" ? "true" : "false");
          REXLOG_INFO("[sst-native] renderer.txt asks for shader constants read through {} pointers", word);
        }
      }
    }
#endif

#if SST_HAS_VULKAN_RENDERER
    void ReportGpu(const rex::gpu::vulkan::VulkanProvider &provider)
    {
      const auto *device = provider.GetVulkanDevice();
      VkPhysicalDeviceMemoryProperties mp = {};
      device->GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceMemoryProperties(device->GetPhysicalDevice(), &mp);
      uint64_t local = 0;

      for (uint32_t i = 0; i < mp.memoryHeapCount; ++i)
      {
        if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
          local = std::max<uint64_t>(local, mp.memoryHeaps[i].size);
      }

      sst::menu::OnGpuDetected(local >> 20, device->GetProperties().deviceName);
    }
#endif

    // Locks the renderer for a hook (no render thread); empty when inactive
    std::unique_lock<std::mutex> Enter()
    {
      if (!g_active.load(std::memory_order_acquire))
        return {};

      std::unique_lock lock(g_state->mutex);

      if (!g_active.load(std::memory_order_acquire))
        return {};

      return lock;
    }

    // Runs a hooked call or queues it for the render thread. fill(Command&) sets its arguments; copy(Capture&, Command&) adds the guest memory it reads (render thread only)
    template <typename Fill, typename Copy>
    void Issue(const uint8_t *base, Command::Kind kind, Fill &&fill, Copy &&copy)
    {
      State &s = *g_state;
      shadow_skip::NoteIssued(); // (an engine object draw that issues this isn't one to skip whole)

      if (!s.threaded)
      {
        auto lock = Enter();

        if (!lock)
          return;

        s.base = base;
        Command c;
        c.kind = kind;
        fill(c);
        Execute(s, c);
        return;
      }

      if (!g_active.load(std::memory_order_acquire))
        return;

      Capture cap(s);

      if (!s.base)
        s.base = base;

      Command &c = cap.New(kind);
      fill(c);
      copy(cap, c);
      cap.Submit();
    }

    // A draw's textures and vertex data that the game may rewrite before the render thread gets to the draw
    void CopyDrawData(Capture &cap, const DrawCall &call)
    {
      // UI-sized: few vertices (a sprite, a line of text)
      constexpr uint32_t kUiDrawVertices = 256;
      const bool ui = !cap.DepthTested(call.device);

      // How many vertices a UI draw reads (it sizes their vertex copies); 3D draws copy only watched buffers, whole
      uint32_t vertices = 0;

      if (ui && !call.up_data)
      {
        auto t = cap.Time(CapturePerf::kIndexScan);
        vertices = cap.DrawVertices(call.device, call);
      }

      const bool ui_sized = ui && (call.up_data ? call.count <= kUiDrawVertices : vertices && vertices <= kUiDrawVertices);

      {
        auto t = cap.Time(CapturePerf::kTextures);
        cap.Textures(call.device, ui_sized);
      }

      if (!call.up_data)
      {
        auto t = cap.Time(CapturePerf::kVertices);
        cap.Vertices(call.device, vertices, ui, call);
      }
    }

    void IssueDraw(const uint8_t *base, const DrawCall &call)
    {
      Issue(
          base, Command::kDraw, [&](Command &c)
          {
            c.draw = call;
            c.draw.free_serial = sst::heap::FreeSerial(); },
          [&](Capture &cap, Command &)
          {
            cap.Device(call.device);

            if (sst::cvars::native_draw_copies.Get())
              CopyDrawData(cap, call);

            if (call.up_data)
              cap.Range(call.up_data, call.up_stride * (call.start + call.count)); // the vertices themselves
          });
    }

    // Render-target trace text
    void IssueEvent(const uint8_t *base, uint32_t device, const std::string &text)
    {
      Issue(
          base, Command::kEvent,
          [&](Command &c)
          {
            c.device = device;
            c.data = reinterpret_cast<const uint8_t *>(text.data());
            c.size = uint32_t(text.size());
          },
          [&](Capture &cap, Command &c)
          {
            c.data = cap.Bytes(text.data(), text.size());
            cap.Device(device);
          });
    }

    // BeginVertices' arguments, until the matching EndVertices
    struct PendingVertices
    {
      uint32_t device = 0, prim = 0, count = 0, stride = 0, data = 0;
    };

    thread_local PendingVertices t_pending_vertices;

    // Logs each new kind (primitive type, stride) of immediate-mode draw once
    void LogImmediateDraw(const PendingVertices &p)
    {
      static uint32_t logged_kinds[16];
      static uint32_t logged = 0;
      const uint32_t kind = p.prim | p.stride << 8;

      for (uint32_t i = 0; i < logged; ++i)
        if (logged_kinds[i] == kind)
          return;

      if (logged >= 16)
        return;

      logged_kinds[logged++] = kind;
      REXLOG_INFO("[sst-native] immediate-mode draw (BeginVertices/EndVertices): prim {} vertices {} stride {}", p.prim, p.count, p.stride);
    }
  }

  // Lifetime

  void Initialize(rex::kernel::GuestAddressSpace &memory)
  {
    rex::gpu::GraphicsProvider *provider = sst::gpu::Provider();

    if (!provider)
    {
      REXLOG_ERROR("[sst-native] the sst graphics driver has no graphics device - native renderer disabled");
      return;
    }

    // The game's GPU waits sleep until the command processor writes a fence (src/perf/cpu_waits.cpp)
    sst::gpu::SetProgressCallback(&sst::perf::OnGpuProgress);
    sst::perf::SetGpuProgressConnected(true);

    // The driver's provider decides the backend (sst.gpu_api; iOS: Metal)
    std::unique_ptr<gfx::Device> device;
    const uint32_t api = sst::gpu::Api();
    g_vulkan = api == sst::gpu::kApiVulkan;

    if (api == sst::gpu::kApiMetal)
    {
#if SST_HAS_METAL
      // On the driver's MTLDevice and MTLCommandQueue: the queue orders each frame before the presenter's copy of it
      void *mtl_device = nullptr, *mtl_queue = nullptr;

      if (!sst::gpu::MetalObjects(&mtl_device, &mtl_queue) || !mtl_device || !mtl_queue)
      {
        REXLOG_ERROR("[sst-native] the sst graphics driver is on Metal but gave no Metal device - native renderer disabled");
        return;
      }

      ReadRendererTxt();
      std::string name;
      const uint64_t memory_mb = gfx::metal::DeviceMemoryMB(mtl_device, &name);
      sst::menu::OnGpuDetected(memory_mb, name);
      std::string why;
      device = gfx::metal::CreateDevice(mtl_device, mtl_queue, &why);

      if (!device)
      {
        REXLOG_ERROR("[sst-native] Metal can't run the native renderer here ({}) - native renderer disabled", why);
        return;
      }

      g_metal = true;
      REXLOG_INFO("[sst-native] graphics API: Metal");
#else
      REXLOG_ERROR("[sst-native] the sst graphics driver is on Metal, but this build has no Metal renderer - native renderer disabled");
      return;
#endif
    }
    else if (g_vulkan)
    {
#if SST_HAS_VULKAN_RENDERER
      const auto &vulkan = *static_cast<const rex::gpu::vulkan::VulkanProvider *>(provider);
      ReportGpu(vulkan);
      device = gfx::vulkan::CreateDevice(vulkan);
#endif
      if (!device)
      {
        REXLOG_ERROR("[sst-native] the Vulkan device can't run the native renderer - native renderer disabled");
        return;
      }

      REXLOG_INFO("[sst-native] graphics API: Vulkan");
    }
    else
    {
#if !defined(_WIN32)
      REXLOG_ERROR("[sst-native] the sst graphics driver is on neither Vulkan nor Metal - native renderer disabled");
      return;
#else
      const auto *d3d12 = static_cast<const D3D12Provider *>(provider);

      if (!d3d12->GetDevice())
      {
        REXLOG_ERROR("[sst-native] the sst graphics driver has no D3D12 device - native renderer disabled");
        return;
      }

      InstallPresentHook(*d3d12);
      ReportGpu(*d3d12);
      device = gfx::d3d12::CreateDevice(*d3d12);
#endif
    }

    auto state = std::make_unique<State>();
    state->shaders.Initialize(device ? device->shader_format() : gfx::ShaderFormat::kDxil, sst::paths::DataDir() / "cache" / "shaders");

    // The game's frame: 1280x720, or 1280x1024 in its own 4:3 mode
    const uint32_t frame_h = sst::menu::NativeFourThree() ? 1024 : 720;

    if (sst::cvars::native_write_watch.Get())
      write_watch::Install(&memory);

    if (!state->renderer.Initialize(std::move(device), &state->shaders, memory.GetPhysicalMembase(), 1280, frame_h))
    {
      REXLOG_ERROR("[sst-native] renderer setup failed - native renderer disabled");
      state->shaders.Shutdown();
      return;
    }

    const sst::gpu::FrameSource source = {&state->renderer, AcquireThunk, ReleaseThunk, DisplayAspectThunk, FormatThunk};
    sst::gpu::SetFrameSource(&source);
    const bool threaded = sst::cvars::native_render_thread.Get();

    if (threaded)
      StartRenderThread(*state);

    g_state = state.release();
    g_active.store(true, std::memory_order_release);
    REXLOG_INFO("[sst-native] native renderer active (1280x{}), {}", frame_h, threaded ? "draws recorded on a separate render thread" : "draws recorded on the game thread");
  }

  void Shutdown()
  {
    if (!g_active.load())
      return;

    State *s = g_state;
    g_active.store(false); // hooks stop issuing commands
    hitch::Shutdown();
    StopRenderThread(*s);
    std::lock_guard lock(s->mutex);    // no hook is inside the renderer now
    sst::gpu::SetFrameSource(nullptr); // waits for a copy in progress in the driver
    s->shaders.Shutdown();
    s->renderer.Shutdown();
    // g_state is left allocated: a late hook call only sees g_active == false
  }

  bool Active()
  {
    return g_active.load(std::memory_order_acquire);
  }

  // Hooks

  void OnCreateShader(const uint8_t *base, uint32_t container, uint32_t object)
  {
    if (!Active())
      return;

    // Container header: +0 magic (0x102A11xx), +4 / +8 the sizes of its two parts
    if ((Be32(base, container) & 0xFFFFFF00u) != 0x102A1100u)
      return;

    const uint32_t size = Be32(base, container + 4) + Be32(base, container + 8);

    if (size == 0 || size > (1u << 20))
      return;

    const uint8_t *host = HostPtr(base, container);
    Issue(
        base, Command::kShader,
        [&](Command &c)
        {
          c.data = host;
          c.size = size;
          c.object = object;
        },
        [&](Capture &cap, Command &c)
        { c.data = cap.Bytes(host, size); }); // the container may be a temporary buffer
  }

  bool KeepGenericShader(const uint8_t *base, uint32_t container)
  {
    if (!Active() || !container || !sst::cvars::native_generic_shaders.Get() || (Be32(base, container) & 0xFFFFFF00u) != 0x102A1100u)
      return false;

    const uint32_t size = Be32(base, container + 4) + Be32(base, container + 8);

    if (size < 36 || size > (1u << 20) || g_state->shaders.CanDraw(HostPtr(base, container), size))
      return false;

    if (sst::cvars::native_save_light_shaders.Get())
      OnCreateShader(base, container, 0); // (saved to cache/containers)

    static std::atomic<uint32_t> s_kept{0};

    if (const uint32_t n = s_kept.fetch_add(1) + 1; n <= 3 || n % 25 == 0)
      REXLOG_INFO("[sst-native] {} shader(s) the game compiled for its lights are not in the shader pack: it draws those materials with their generic shaders", n);

    return true;
  }

  bool OnDrawIndexedHook(const uint8_t *base, const HookArgs &a, const PPCContext &ctx)
  {
    if (!Active())
      return false;

    // (a shadow caster the renderer leaves out: not captured, and D3D's own draw skipped too)
    if (shadow_skip::DropDraw(base, a.r3, a.r4, a.r5, a.r6, a.r7, ctx))
      return true;

    OnDrawIndexed(base, a);
    return false;
  }

  bool SkipDroppedD3D()
  {
    return sst::cvars::shadow_skip_d3d.Get();
  }

  void OnDrawIndexed(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    DrawCall call;
    call.device = a.r3;
    call.prim = a.r4;
    call.indexed = true;
    call.base_vertex = a.r5;
    call.start = a.r6;
    call.count = a.r7;
    IssueDraw(base, call);
  }

  void OnDraw(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    DrawCall call;
    call.device = a.r3;
    call.prim = a.r4;
    call.start = a.r5;
    call.count = a.r6;
    IssueDraw(base, call);
  }

  void OnDrawUP(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    if (!a.r6 || !a.r7 || a.r7 > 256 || !a.r5 || a.r5 > (1u << 20))
      return;

    DrawCall call;
    call.device = a.r3;
    call.prim = a.r4;
    call.count = a.r5;
    call.up_data = a.r6;
    call.up_stride = a.r7;
    IssueDraw(base, call);
  }

  void OnBeginVertices(const HookArgs &a, uint32_t data)
  {
    if (!Active())
      return;

    t_pending_vertices = {a.r3, a.r4, a.r5, a.r6, data};
  }

  void OnDrawUPDone()
  {
    t_pending_vertices = {};
  }

  void OnEndVertices(const uint8_t *base, const HookArgs &a)
  {
    const PendingVertices p = t_pending_vertices;
    t_pending_vertices = {};

    if (!Active())
      return;

    if (!p.data || p.device != a.r3 || !p.count || p.count > (1u << 20) || !p.stride || p.stride > 256)
      return;

    LogImmediateDraw(p);
    DrawCall call;
    call.device = p.device;
    call.prim = p.prim;
    call.count = p.count;
    call.up_data = p.data;
    call.up_stride = p.stride;
    call.immediate = true;
    IssueDraw(base, call);
  }

  void OnClear(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    Issue(
        base, Command::kClear,
        [&](Command &c)
        {
          c.device = a.r3;
          c.flags = a.r6;
          c.color = a.r7;
          c.z = float(a.f1);
          c.stencil = a.r9; // (z took f1)
        },
        [&](Capture &cap, Command &)
        { cap.Device(a.r3); });
  }

  void OnResolve(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    ResolveCall call;
    call.device = a.r3;
    call.flags = a.r4;
    call.src_rect = a.r5;
    call.dst_texture = a.r6;
    call.dst_point = a.r7;
    call.level = a.r8;
    call.slice = a.r9;
    call.clear_color = a.r10;
    call.clear_z = float(a.f1);
    Issue(
        base, Command::kResolve, [&](Command &c)
        { c.resolve = call; },
        [&](Capture &cap, Command &)
        {
          cap.Device(call.device);
          cap.Range(call.src_rect, 16);    // D3DRECT
          cap.Range(call.dst_point, 8);    // D3DPOINT
          cap.Range(call.clear_color, 16); // D3DVECTOR4

          if (Plausible(call.dst_texture))
            cap.Range(call.dst_texture + 0x1C, 24); // the texture's fetch constant
        });
  }

  void OnResolveVariant(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    IssueEvent(base, a.r3, std::format("resolve variant sub_82311120 r3-r10 {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} f1 {}", a.r3, a.r4, a.r5, a.r6, a.r7, a.r8, a.r9, a.r10, a.f1));
  }

  void OnSetPredication(const uint8_t *base, const HookArgs &a)
  {
    if (!Active())
      return;

    IssueEvent(base, a.r3, std::format("SetPredication {:08X}", a.r4));
  }

  void OnSwap()
  {
    if (!Active())
      return;

    hitch::OnGameFrame();
    State &s = *g_state;

    if (!s.threaded)
    {
      auto lock = Enter();

      if (!lock)
        return;

      Command c;
      c.kind = Command::kSwap;
      Execute(s, c);
      return;
    }

    Capture cap(s);

    if (!s.game_thread_boosted)
    {
      s.game_thread_boosted = true;

      if (sst::cvars::native_game_thread_priority.Get())
      {
#if defined(_WIN32)
        const bool ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) != 0;
#elif defined(__APPLE__)
        // macOS: the user-interactive QoS class (no privileges needed) keeps the thread on the performance cores
        const bool ok = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
#elif defined(__ANDROID__)
        // Android: the display threads' priority (apps may raise their own threads)
        sst::android::BoostCurrentThread("game rendering");
        const bool ok = true;
#else
        const bool ok = false; // (raising a thread's priority needs privileges on Linux)
#endif
        REXLOG_INFO("[sst-native] game rendering thread priority raised to above normal{}", ok ? "" : " (failed)");
      }
    }

    NoteSwap(s);

#if defined(__ANDROID__)
    sst::android::GameFrameDone(); // (ADPF frame time, thread load)
#endif
    cap.New(Command::kSwap);
    cap.Submit();
    cap.EndFrame();
    s.renderer.HoldForPipelines(); // (a loading screen / a court just come on, with pipelines compiling: a longer load instead of missing materials)
    LogCapturePerf(s);
  }
}