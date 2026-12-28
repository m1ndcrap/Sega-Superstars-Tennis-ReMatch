// Native graphics driver, guest vblanks, and frame presentation

#include "sst_graphics_system.h"
#if SST_DRIVER_VULKAN
#include "gpu/native/gfx/vulkan/vulkan_gfx.h"
#endif

#include "platform/cvars.h"
#include "gpu/frame_source.h"
#include "platform/late_frames.h"
#include "gpu/app_background.h"
#if defined(SST_GPU_BACKGROUND_GATE)
#include <SDL3/SDL_events.h>
#endif
#if defined(__ANDROID__)
#include "gpu/driver/android_vulkan.h"

#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
#endif
#if SST_DRIVER_METAL
#include "metal_presenter.h"
#endif

#include <rex/chrono.h>
#include <rex/driver_context.h>
#include <rex/logging/log_category.h>

#if defined(_WIN32)
#include "gpu/d3d12_setup.h"
#include "gpu/xenos/host/d3d12/d3d12_objects.h"
#include "gpu/xenos/host/d3d12/d3d12_presenter.h"
#include "gpu/xenos/host/d3d12/d3d12_provider.h"
#endif
#if SST_DRIVER_VULKAN
#include "gpu/xenos/host/vulkan/vulkan_provider.h"
#include "gpu/xenos/host/xenos_presentation.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <dwmapi.h>
#else
#include <cerrno>
#include <ctime>
#include <pthread.h>
#include <sched.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#if TARGET_OS_IPHONE
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#define SST_DISPLAY_LINK 1
#endif
#elif defined(__ANDROID__)
#include "platform/android_app.h"

#include <android/choreographer.h>
#include <android/looper.h>
#define SST_DISPLAY_LINK 1
#endif

SST_CVAR(int32_t, vblank_spin_us, 400, "Apple: how long before each guest vblank the vblank thread stops sleeping and spins (microseconds)");
SST_CVAR(int32_t, vblank, 2, "Guest vblank pacing: 0 the SDK's timer, 1 a precise 60 Hz timer, 2 locked to the display's refresh when it is ~60 Hz (else the precise timer)");
#if SST_DRIVER_VULKAN
// sdk/src/gpu/xenos/host/vulkan/vulkan_presenter.cpp
namespace rex::gpu::vulkan
{
  bool SstDirectPaintReady();
  void SstSetDirectFrame(VkImage image, VkFormat format);
  void SstSetFrameFit(u32 width, u32 height, u32 aspect_x, u32 aspect_y);
}
#endif

SST_CVAR_DECLARE(bool, vsync);
#if defined(__ANDROID__)
SST_CVAR(bool, vk_display_scaling, true, "Give the screen frames of the game's own resolution and let the display hardware stretch them to the window, instead of the GPU (Android; everything shown is drawn at that resolution anyway)");
SST_CVAR(bool, vk_direct_paint, true, "Paint the renderer's finished frame on the screen straight from its own image on the thread that has it (needs vk_present_thread), without copying it into the presenter's first (a full-frame GPU copy less)");
SST_CVAR(bool, vk_present_thread, true, "Present on a thread of its own: the guest's swap only hands the frame over, so the presenter's waits (swapchain image, old paints, the copy) never hold up the game");
SST_CVAR(bool, vk_mailbox_vsync, true, "VSync on: MAILBOX (the display shows the newest finished frame at each refresh; the guest vblank paces the game) instead of FIFO (presenting waits for a free swapchain image)");
#else
SST_CVAR(bool, vk_display_scaling, false, "Give the screen frames of the game's own resolution and let the display hardware stretch them to the window, instead of the GPU (Android; everything shown is drawn at that resolution anyway)");
SST_CVAR(bool, vk_direct_paint, false, "Paint the renderer's finished frame on the screen straight from its own image on the thread that has it (needs vk_present_thread), without copying it into the presenter's first (a full-frame GPU copy less)");
SST_CVAR(bool, vk_present_thread, false, "Present on a thread of its own: the guest's swap only hands the frame over, so the presenter's waits (swapchain image, old paints, the copy) never hold up the game");
SST_CVAR(bool, vk_mailbox_vsync, false, "VSync on: MAILBOX (the display shows the newest finished frame at each refresh; the guest vblank paces the game) instead of FIFO (presenting waits for a free swapchain image)");
#endif
SST_CVAR(int32_t, vblank_lead_ms, 8, "sst.vblank 2: guest vblanks come this many ms before the display's vblank, so each new frame reaches the presenter before the repaint");

namespace sst::gpu
{
  namespace
  {
    // QPC on Windows; steady_clock nanoseconds elsewhere
    int64_t Ticks()
    {
#if defined(_WIN32)
      LARGE_INTEGER t;
      QueryPerformanceCounter(&t);
      return t.QuadPart;
#else
      return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
    }

    double TicksPerSecond()
    {
#if defined(_WIN32)
      LARGE_INTEGER f;
      QueryPerformanceFrequency(&f);
      return double(f.QuadPart);
#else
      return 1e9;
#endif
    }

#if defined(SST_DISPLAY_LINK)
    // The display's refreshes in Ticks() units: iOS's CADisplayLink, Android's Choreographer
    std::atomic<int64_t> g_link_vblank{0}, g_link_period{0};
#endif

#if defined(SST_DISPLAY_LINK) && defined(__ANDROID__)
    // On Android, choreographer frame callbacks on a looper thread of their own. Their time is CLOCK_MONOTONIC nanoseconds, as Ticks(); the period is the shortest recent gap between them
    void ChoreographerTick(int64_t frame_ns, void *data)
    {
      static int64_t last = 0, best = 0;
      static int count = 0;

      if (last && frame_ns > last)
      {
        const int64_t gap = frame_ns - last;

        if (gap > 4'000'000 && gap < 50'000'000 && (!best || gap < best))
          best = gap;

        if (++count >= 120)
        {
          if (best)
            g_link_period.store(best, std::memory_order_relaxed);

          best = 0;
          count = 0;
        }
        else if (!g_link_period.load(std::memory_order_relaxed) && best)
        {
          g_link_period.store(best, std::memory_order_relaxed);
        }
      }

      last = frame_ns;

      if (g_link_vblank.exchange(frame_ns, std::memory_order_acq_rel) == 0)
        REXLOG_INFO("[sst-gpu] display link: first Choreographer frame");

      AChoreographer_postFrameCallback64(static_cast<AChoreographer *>(data), ChoreographerTick, data);
    }

    void StartDisplayLink()
    {
      sst::android::RaiseCurrentThreadPriority(-8, "display link");

      if (!ALooper_prepare(0))
      {
        REXLOG_WARN("[sst-gpu] display link: no looper");
        return;
      }

      AChoreographer *choreographer = AChoreographer_getInstance();

      if (!choreographer)
      {
        REXLOG_WARN("[sst-gpu] display link: no Choreographer");
        return;
      }

      AChoreographer_postFrameCallback64(choreographer, ChoreographerTick, choreographer);
      REXLOG_INFO("[sst-gpu] display link started (Choreographer)");

      for (;;)
        ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
    }
#endif

#if defined(SST_DISPLAY_LINK) && defined(__APPLE__)
    void LinkTick(id, SEL, id link)
    {
      const auto get = reinterpret_cast<double (*)(id, SEL)>(objc_msgSend);
      const double ts = get(link, sel_registerName("timestamp")), next = get(link, sel_registerName("targetTimestamp"));

      if (next > ts && next - ts < 0.1)
        g_link_period.store(int64_t((next - ts) * 1e9), std::memory_order_relaxed);

      // Convert mach_absolute_time timestamps to steady_clock using the current clock offset
      static mach_timebase_info_data_t tb = []
      {
        mach_timebase_info_data_t t = {};
        mach_timebase_info(&t);
        return t;
      }();
      const int64_t mach_ns = int64_t(double(mach_absolute_time()) * double(tb.numer) / double(tb.denom));
      const int64_t host = Ticks() + (int64_t(ts * 1e9) - mach_ns);

      if (g_link_vblank.exchange(host, std::memory_order_acq_rel) == 0)
        REXLOG_INFO("[sst-gpu] display link: first refresh ({:.2f} Hz)", next > ts ? 1.0 / (next - ts) : 0.0);
    }

    void StartDisplayLink()
    {
      REXLOG_INFO("[sst-gpu] display link: starting");
      Class cls = objc_allocateClassPair(objc_getClass("NSObject"), "SSTDisplayLinkTarget", 0);

      if (!cls)
      {
        REXLOG_WARN("[sst-gpu] display link: no target class");
        return;
      }

      class_addMethod(cls, sel_registerName("tick:"), reinterpret_cast<IMP>(LinkTick), "v@:@");
      objc_registerClassPair(cls);

      const auto send = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend);
      id target = send(send(reinterpret_cast<id>(cls), sel_registerName("alloc")), sel_registerName("init"));
      Class link_class = objc_getClass("CADisplayLink");

      if (!target || !link_class)
      {
        REXLOG_WARN("[sst-gpu] display link: {}", !target ? "no target" : "no CADisplayLink class");
        return;
      }

      id link = reinterpret_cast<id (*)(id, SEL, id, SEL)>(objc_msgSend)(reinterpret_cast<id>(link_class), sel_registerName("displayLinkWithTarget:selector:"), target, sel_registerName("tick:"));

      if (!link)
      {
        REXLOG_WARN("[sst-gpu] display link: not made");
        return;
      }

      // Use the game's 60 Hz rate, even on 120 Hz ProMotion displays
      reinterpret_cast<void (*)(id, SEL, long)>(objc_msgSend)(link, sel_registerName("setPreferredFramesPerSecond:"), 60);

      // Use a separate run loop because the app owns the main loop
      id loop = send(reinterpret_cast<id>(objc_getClass("NSRunLoop")), sel_registerName("currentRunLoop"));
      reinterpret_cast<void (*)(id, SEL, id, id)>(objc_msgSend)(link, sel_registerName("addToRunLoop:forMode:"), loop, reinterpret_cast<id>(const_cast<__CFString *>(kCFRunLoopDefaultMode)));
      REXLOG_INFO("[sst-gpu] display link started");
      CFRunLoopRun();
    }
#endif

#if defined(SST_GPU_BACKGROUND_GATE)
    // Phone lifecycle events (iOS, Android) gate GPU submissions and presentation (gpu/app_background.h)
    bool SDLCALL OnAppEvent(void *, SDL_Event *e)
    {
      switch (e->type)
      {
      case SDL_EVENT_DID_ENTER_BACKGROUND: // Block GPU work after the game's pause input
        background::Close();

        // Pause the guest clock and vblanks to prevent movie playback catch-up
        rex::Clock::SetGuestClockPaused(true);
        REXLOG_INFO("[sst-gpu] app in the background: GPU work and the guest's clock held until it is back");
        break;

      case SDL_EVENT_WILL_ENTER_FOREGROUND:
      case SDL_EVENT_DID_ENTER_FOREGROUND:
        if (background::InBackground())
        {
          background::Set(false);
          rex::Clock::SetGuestClockPaused(false);
          REXLOG_INFO("[sst-gpu] app back in the foreground: GPU work and the guest's clock resume");
        }
        break;

      default:
        break;
      }

      return true;
    }

    void InstallAppEventWatch()
    {
      static bool installed = false;

      if (installed)
        return;

      installed = true;
      SDL_AddEventWatch(OnAppEvent, nullptr);
      REXLOG_INFO("[sst-gpu] background gate installed (no GPU work while the app is in the background)");
    }
#endif
  }

  // Graphics driver

  rex::Result<void> SstGraphicsDriver::Initialize(rex::IDriverContext &context)
  {
    if (registry_)
      return rex::Ok();

    if (auto base = XenosGraphicsDriverBase::Initialize(context); !base)
      return base;

    registry_ = &context.GetSettingsRegistry();
    context_ = &context;
    (void)sst::cvars::Register(*registry_);
#if SST_DRIVER_VULKAN
    (void)registry_->Register(vulkan_settings_);
#endif
#if defined(_WIN32)
    (void)registry_->Register(d3d12_settings_);
#endif
    return rex::Ok();
  }

  void SstGraphicsDriver::Shutdown()
  {
    SetProvider(nullptr, kApiD3D12);
    XenosGraphicsDriverBase::Shutdown();

    if (!registry_)
      return;

#if SST_DRIVER_VULKAN
    registry_->Unregister(vulkan_settings_);
#endif
#if defined(_WIN32)
    registry_->Unregister(d3d12_settings_);
#endif
    registry_->Unregister(sst::cvars::Owner());
    registry_ = nullptr;
    context_ = nullptr;
  }

  void SstGraphicsDriver::CreateProvider(bool with_presentation)
  {
#if SST_DRIVER_METAL
    // Metal shares the renderer's device and queue and presents through CAMetalLayer
    // iOS: Metal only. macOS: Metal when supported, otherwise Vulkan (MoltenVK), with a gpu_api override
#if SST_DRIVER_VULKAN
    const bool want_metal = sst::cvars::Text("gpu_api") != "vulkan";
#else
    const bool want_metal = true;
#endif

    if (want_metal)
    {
      auto provider = metal::MetalProvider::Create();
#if SST_DRIVER_VULKAN
      std::string why;

      if (provider && !provider->CanRunRenderer(&why))
      {
        REXLOG_INFO("[sst-gpu] Metal can't run the native renderer here ({}): Vulkan (MoltenVK) instead", why);
        provider.reset();
      }
#endif

      if (provider)
      {
        provider_ = std::move(provider);
        SetProvider(provider_.get(), kApiMetal);
        metal_ = true;
#if defined(SST_GPU_BACKGROUND_GATE)
        InstallAppEventWatch();
#endif
        REXLOG_INFO("[sst-gpu] graphics API: Metal");
        (void)with_presentation;
        return;
      }

#if !SST_DRIVER_VULKAN
      REXLOG_ERROR("[sst-gpu] Metal is not available: nothing can be drawn");
      (void)with_presentation;
      return;
#endif
    }
    else
    {
      REXLOG_INFO("[sst-gpu] sst.gpu_api = vulkan: Vulkan (MoltenVK) instead of Metal");
    }
#endif
#if SST_DRIVER_VULKAN
    // Select sst.gpu_api from video settings; non-Windows desktop uses Vulkan
#if defined(_WIN32)
    if (sst::cvars::Text("gpu_api") == "vulkan")
#endif
    {
#if defined(__ANDROID__)
      // The phone's own driver, or Mesa Turnip through adrenotools when the own one can't run the renderer (sst.android_gpu_driver)
      android::ChooseVulkanDriver();
#endif
      // Disable GPU emulation; sdk/ enables native renderer features
      auto vk = rex::gpu::vulkan::VulkanProvider::Create(false, with_presentation, vulkan_settings_.device.Get(), vulkan_settings_);
      bool too_old = false;

#if defined(_WIN32)
      // Fall back to D3D12 without Vulkan 1.3 or dynamic rendering
      if (vk)
      {
        const auto &p = vk->GetVulkanDevice()->GetProperties();

        if ((VK_API_VERSION_MAJOR(p.apiVersion) == 1 && VK_API_VERSION_MINOR(p.apiVersion) < 3) || !p.dynamicRendering)
        {
          REXLOG_WARN("[sst-gpu] Vulkan: {}'s driver offers Vulkan {}.{} (the native renderer needs 1.3) - D3D12 instead. Updating the graphics driver brings Vulkan 1.3", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion));
          vk.reset();
          too_old = true;
        }
      }
#endif

      provider_ = std::move(vk);

      if (provider_)
      {
        vulkan_ = true;
        SyncPresentMode();
        SetProvider(provider_.get(), kApiVulkan);
#if defined(SST_GPU_BACKGROUND_GATE)
        InstallAppEventWatch();
#endif
        REXLOG_INFO("[sst-gpu] graphics API: Vulkan");
        return;
      }

      if (!too_old)
        REXLOG_ERROR("[sst-gpu] Vulkan is not available");
    }

#if defined(_WIN32)
    // D3D12 provider supports headless and windowed use
    provider_ = rex::gpu::d3d12::D3D12Provider::Create(ChooseAdapter(d3d12_settings_.adapter.Get()), d3d12_settings_);
    SetProvider(provider_.get(), kApiD3D12);
#endif
#endif
  }

#if defined(__ANDROID__)
  bool SstGraphicsDriver::BeginPresent()
  {
    // (nothing while the app is in the background: its surface is going or gone)
    if (background::InBackground())
      return false;

    if (const rex::NativeWindow *current = GetSurfaceWindow(); current && current->sdl)
    {
      // SDL keeps the activity's surface in the window's properties: null while there's none, another one after the app was in the background
      void *anw = SDL_GetPointerProperty(SDL_GetWindowProperties(static_cast<SDL_Window *>(current->sdl)), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);

      if (anw != current->window)
      {
        rex::NativeWindow next = *current;
        next.type = anw ? rex::NativeWindow::Type::kAndroid : rex::NativeWindow::Type::kNone;
        next.window = anw;
        ReplaceSurfaceWindow(next);
        REXLOG_INFO("[sst-gpu] Android: {}", anw ? "the activity's new surface: presenting into it" : "the activity's surface is gone: not presenting until there's a new one");
      }

      if (!anw)
        return false;
    }

    return XenosGraphicsDriverBase::BeginPresent();
  }
#endif

#if SST_DRIVER_VULKAN
  void SstGraphicsDriver::SyncPresentMode()
  {
    const int vsync = sst::cvars::vsync.Get() ? 1 : 0;
    const int previous = present_vsync_.exchange(vsync);

    if (previous == vsync)
      return;

    // Use FIFO with VSync; otherwise allow IMMEDIATE
    sst::cvars::Set("gpu.vulkan.allow_present_mode_immediate", vsync ? "false" : "true");
    const bool mailbox = vsync && sst::cvars::vk_mailbox_vsync.Get();
    sst::cvars::Set("gpu.vulkan.allow_present_mode_mailbox", mailbox ? "true" : "false");
    sst::cvars::Set("gpu.vulkan.allow_present_mode_fifo_relaxed", "false");
    REXLOG_INFO("[sst-gpu] Vulkan present mode: {}", !vsync ? "IMMEDIATE (VSync off)" : mailbox ? "MAILBOX if the surface has it, else FIFO (VSync on, sst_vk_mailbox_vsync)"
                                                                                                : "FIFO (VSync on)");

    // Recreate the swapchain via a same-size resize
    if (previous >= 0 && context_)
      context_->PostToUIThread([this]
                               {
        if (rex::gpu::Presenter *p = GetHostPresenter())
          p->OnSurfaceResize(); });
  }
#endif

  std::unique_ptr<rex::gpu::CommandProcessor> SstGraphicsDriver::CreateCommandProcessor() { return std::make_unique<SstCommandProcessor>(this, title_info_, *physical_memory_, *write_watch_, *guest_interrupts_); }

  rex::Result<void> SstGraphicsDriver::AttachTitle(const rex::TitleInfo &info, rex::IPhysicalMemory &memory, rex::IPhysicalWriteWatch &watch, rex::IGuestInterrupts &interrupts)
  {
    if (auto base = XenosGraphicsDriverBase::AttachTitle(info, memory, watch, interrupts); !base)
      return base;

    if (sst::cvars::vblank.Get() <= 0 || !IsVSyncEnabled())
      return rex::Ok();

    // Replace the SDK's vblank thread
    vsync_worker_running_ = false;
    vsync_worker_thread_ = rex::ScopeGuard();
    auto thread = guest_interrupts_->StartHostThread("SST VSync", [this](std::stop_token stop)
                                                     { VblankLoop(stop); });

    if (!thread)
      return rex::Err(rex::ErrorCategory::kRuntime, "[sst-gpu] the vblank thread didn't start: " + thread.error().message);

    vblank_thread_ = std::move(*thread);
    return rex::Ok();
  }

  void SstGraphicsDriver::DetachTitle()
  {
    vblank_thread_ = rex::ScopeGuard();
    XenosGraphicsDriverBase::DetachTitle();
  }

  // Precise 60 Hz guest vblanks; mode 2 syncs to displays within 0.6 Hz using DWM or CADisplayLink
  void SstGraphicsDriver::VblankLoop(const std::stop_token &stop)
  {
    const double guest_hz = std::clamp(double(title_info_.video_mode.refresh_rate), 1.0, 240.0);
    const double qpf = TicksPerSecond();
    const int64_t guest_period = int64_t(qpf / guest_hz);

#if defined(_WIN32)
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    const bool high_resolution = timer != nullptr;

    if (!timer)
      timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);

    using DwmTimingFn = HRESULT(WINAPI *)(HWND, DWM_TIMING_INFO *);
    DwmTimingFn dwm_timing = nullptr;

    if (sst::cvars::vblank.Get() >= 2)
      if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll"))
        dwm_timing = reinterpret_cast<DwmTimingFn>(reinterpret_cast<void *>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")));
#else
    const bool high_resolution = true; // CLOCK_MONOTONIC sleep; mach_wait_until on Apple
#endif

#if defined(__APPLE__)
    // Use high QoS to avoid late iOS wakeups and missed refreshes
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__ANDROID__)
    // (the same on Android: a late wakeup misses the refresh)
    sst::android::RaiseCurrentThreadPriority(-8, "guest vblank");
#endif

#if defined(SST_DISPLAY_LINK)
    if (sst::cvars::vblank.Get() >= 2)
      std::thread([]
                  {
#if defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
        StartDisplayLink(); })
          .detach();
    else
      REXLOG_INFO("[sst-gpu] display link: off (sst.vblank {})", sst::cvars::vblank.Get());
#endif

    // Sleep until shortly before the target, then spin
    auto wait_until = [&](int64_t target)
    {
#if defined(__APPLE__)
      // Apple spin margin: sst.vblank_spin_us
      const int64_t margin = int64_t(qpf * 1e-6 * double(std::clamp(sst::cvars::vblank_spin_us.Get(), 0, 3000)));
#else
      const int64_t margin = int64_t(qpf * (high_resolution ? 0.0008 : 0.0021));
#endif
      const int64_t ahead = target - Ticks() - margin;

#if defined(_WIN32)
      if (ahead > 0 && timer)
      {
        LARGE_INTEGER due;
        due.QuadPart = -std::max<int64_t>(1, int64_t(double(ahead) * 1e7 / qpf));

        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
          WaitForSingleObject(timer, 100);
      }

      while (Ticks() < target && !stop.stop_requested())
        YieldProcessor();
#else
      if (ahead > 0)
      {
#if defined(__APPLE__)
        const int64_t span = std::min<int64_t>(ahead, 100'000'000); // Limit sleep to 100 ms (ns)
        static const mach_timebase_info_data_t tb = []
        {
          mach_timebase_info_data_t t{};
          mach_timebase_info(&t);
          return t;
        }();
        mach_wait_until(mach_absolute_time() + uint64_t(double(span) * double(tb.denom) / double(tb.numer)));
#else
        const int64_t wake = Ticks() + std::min<int64_t>(ahead, 100'000'000); // Limit sleep to 100 ms (ns)
        timespec ts = {time_t(wake / 1'000'000'000), long(wake % 1'000'000'000)};

        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR && !stop.stop_requested())
        {
        }
#endif
      }

      while (Ticks() < target && !stop.stop_requested())
        sched_yield();
#endif
    };

    auto mark = [&]
    {
      last_vblank_time_.store(Ticks(), std::memory_order_release);
      vblank_ticks_.fetch_add(1, std::memory_order_acq_rel);
      MarkVblank();
    };

    int64_t next = Ticks() + guest_period;
    int64_t last_mark = 0;

    // Logging period stats
    uint64_t ticks = 0, synced_ticks = 0, caught_up = 0;
    double late_sum = 0, late_max = 0, display_hz = 0;
    bool logged_mode = false;

    while (!stop.stop_requested())
    {
#if defined(SST_GPU_BACKGROUND_GATE)
      // Suspend guest vblanks in the background without catch-up
      if (background::InBackground())
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        next = Ticks() + guest_period;
        last_mark = 0;
        continue;
      }
#endif

      int64_t target = next, period = guest_period;
      bool synced = false;

      // Align to the nearest display vblank with a lead; keep ticks at least half a period apart
      auto lock_to = [&](int64_t display_vblank, int64_t display_period)
      {
        display_hz = qpf / double(display_period);

        if (std::fabs(display_hz - guest_hz) >= 0.6)
          return;

        period = display_period;
        const int64_t lead = std::clamp<int64_t>(int64_t(double(std::clamp(sst::cvars::vblank_lead_ms.Get(), 0, 14)) * qpf / 1000.0), 0, period * 7 / 8);
        const int64_t vblank = display_vblank - lead;
        const int64_t k = int64_t(std::llround(double(next - vblank) / double(period)));
        target = vblank + k * period;

        if (last_mark && target - last_mark < period / 2)
          target += period;

        synced = true;
      };

#if defined(_WIN32)
      if (dwm_timing)
      {
        DWM_TIMING_INFO ti = {};
        ti.cbSize = sizeof(ti);

        if (SUCCEEDED(dwm_timing(nullptr, &ti)) && ti.qpcRefreshPeriod > 0 && ti.qpcVBlank > 0)
          lock_to(int64_t(ti.qpcVBlank), int64_t(ti.qpcRefreshPeriod));
      }
#endif

#if defined(SST_DISPLAY_LINK)
      {
        const int64_t link_vblank = g_link_vblank.load(std::memory_order_acquire), link_period = g_link_period.load(std::memory_order_relaxed);
        const int64_t t = Ticks();

        if (link_vblank > 0 && link_period > 0 && t - link_vblank < int64_t(qpf) && link_vblank - t < int64_t(qpf))
          lock_to(link_vblank, link_period);
        else if (!logged_mode && ticks < 120)
        {
          // Wait for the first display link tick or a 2 s timeout before logging
          wait_until(next);
          next += guest_period;
          mark();
          ++ticks;
          continue;
        }
      }
#endif

      if (!logged_mode)
      {
        logged_mode = true;
        REXLOG_INFO("[sst-gpu] guest vblank: {} ({:.2f} Hz guest{}, {} timer{})", synced ? "locked to the display refresh" : "precise timer", guest_hz, display_hz > 0 ? std::format(", display {:.2f} Hz", display_hz) : std::string(), high_resolution ? "high-resolution" : "standard", synced ? std::format(", {} ms ahead of the display vblank", std::clamp(sst::cvars::vblank_lead_ms.Get(), 0, 14)) : std::string());
      }

      wait_until(target);

      if (stop.stop_requested())
        break;

      const int64_t marked = Ticks();
      mark();
      ++ticks;
      synced_ticks += synced;
      const double late = double(marked - target) * 1000.0 / qpf;
      late_sum += late;
      late_max = std::max(late_max, late);
      last_mark = target;
      next = target + period;

      // Catch up on missed vblanks, capped at four
      int missed = 0;

      while (Ticks() - next > period / 2 && missed < 4 && !stop.stop_requested())
      {
        mark();
        ++missed;
        next += period;
      }

      if (missed)
      {
        caught_up += missed;

        if (Ticks() - next > period)
          next = Ticks() + period;

        last_mark = next - period;
      }

      if (ticks >= 600)
      {
        REXLOG_INFO("[sst-gpu] guest vblank: {} ticks{}, late {:.2f} ms avg / {:.2f} max, {} caught up", ticks, display_hz > 0 ? std::format(" ({} on display vblanks, display {:.2f} Hz)", synced_ticks, display_hz) : std::string(), late_sum / double(ticks), late_max, caught_up);
        ticks = synced_ticks = caught_up = 0;
        late_sum = late_max = 0;
      }
    }

#if defined(_WIN32)
    if (timer)
      CloseHandle(timer);
#endif
  }

  // Command processor
  namespace
  {
#if defined(_WIN32)
    D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
      D3D12_RESOURCE_BARRIER b = {};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition.pResource = resource;
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = before;
      b.Transition.StateAfter = after;
      return b;
    }
#endif

    // Black placeholder before the first frame
    constexpr float kClearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  }

  SstCommandProcessor::SstCommandProcessor(SstGraphicsDriver *driver, const rex::TitleInfo &info, rex::IPhysicalMemory &memory, rex::IPhysicalWriteWatch &watch, rex::IGuestInterrupts &interrupts) : CommandProcessor(driver, info, memory, watch, interrupts) {}

  SstCommandProcessor::~SstCommandProcessor() { StopPresentThread(); }

  bool SstCommandProcessor::SetupContext()
  {
    vulkan_ = driver().vulkan();
    metal_ = driver().metal();
#if defined(_WIN32)
    const bool ok = vulkan_ ? SetupVulkan() : SetupD3D12();
#else
    bool ok = false;
#if SST_DRIVER_METAL
    // Metal uses a separate command buffer per swap on the shared queue
    ok = metal_;
#endif
#if SST_DRIVER_VULKAN
    if (!metal_)
      ok = vulkan_ && SetupVulkan();
#endif
#endif

    if (!ok)
      return false;

    REXLOG_INFO("[sst-gpu] native backend ready ({}): {}x{} output, emulated draws disabled", metal_ ? "Metal" : vulkan_ ? "Vulkan"
                                                                                                                         : "D3D12",
                kOutputWidth, kOutputHeight);
    return true;
  }

  void SstCommandProcessor::ShutdownContext()
  {
    StopPresentThread();
#if SST_DRIVER_VULKAN
    if (vulkan_)
    {
      ShutdownVulkan();
      return;
    }
#endif
#if defined(_WIN32)
    ShutdownD3D12();
#endif
  }

#if defined(_WIN32)
  bool SstCommandProcessor::SetupD3D12()
  {
    using rex::gpu::d3d12::D3D12Presenter;
    const auto *provider = static_cast<const rex::gpu::d3d12::D3D12Provider *>(driver().GetProvider());
    ID3D12Device *device = provider ? provider->GetDevice() : nullptr;

    if (!device)
    {
      REXLOG_ERROR("[sst-gpu] no D3D12 device");
      return false;
    }

    // Black placeholder in the presenter's output format for direct copying
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = kOutputWidth;
    desc.Height = kOutputHeight;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = D3D12Presenter::kGuestOutputFormat;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    if (FAILED(device->CreateCommittedResource(&rex::gpu::d3d12::objects::kHeapPropertiesDefault, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&output_))))
    {
      REXLOG_ERROR("[sst-gpu] failed to create the output texture");
      return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 1;

    if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtv_heap_))))
    {
      REXLOG_ERROR("[sst-gpu] failed to create the RTV heap");
      return false;
    }

    device->CreateRenderTargetView(output_.Get(), nullptr, rtv_heap_->GetCPUDescriptorHandleForHeapStart());

    for (auto &allocator : allocators_)
    {
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
      {
        REXLOG_ERROR("[sst-gpu] failed to create a command allocator");
        return false;
      }
    }

    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr, IID_PPV_ARGS(&command_list_))))
    {
      REXLOG_ERROR("[sst-gpu] failed to create the command list");
      return false;
    }

    command_list_->Close();

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
    {
      REXLOG_ERROR("[sst-gpu] failed to create the fence");
      return false;
    }

    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (!fence_event_)
    {
      REXLOG_ERROR("[sst-gpu] failed to create the fence event");
      return false;
    }

    return true;
  }

  void SstCommandProcessor::ShutdownD3D12()
  {
    // Wait for in-flight work before releasing resources
    if (fence_ && fence_->GetCompletedValue() < fence_value_ && fence_event_)
    {
      fence_->SetEventOnCompletion(fence_value_, fence_event_);
      WaitForSingleObject(fence_event_, INFINITE);
    }

    if (fence_event_)
    {
      CloseHandle(fence_event_);
      fence_event_ = nullptr;
    }

    command_list_.Reset();

    for (auto &allocator : allocators_)
      allocator.Reset();

    rtv_heap_.Reset();
    output_.Reset();
    fence_.Reset();
  }

  bool SstCommandProcessor::WaitForFrameSlot(uint32_t slot)
  {
    const uint64_t needed = slot_fence_values_[slot];

    if (fence_->GetCompletedValue() >= needed)
      return true;

    if (FAILED(fence_->SetEventOnCompletion(needed, fence_event_)))
      return false;

    WaitForSingleObject(fence_event_, INFINITE);
    return true;
  }
#endif

#if SST_DRIVER_VULKAN
  bool SstCommandProcessor::SetupVulkan()
  {
    const auto *device = static_cast<const rex::gpu::vulkan::VulkanProvider *>(driver().GetProvider())->GetVulkanDevice();
    const auto &dfn = device->GetFunctions();

    // Load vkCmdCopyImage outside the SDK function table
    vk_copy_image_ = reinterpret_cast<PFN_vkCmdCopyImage>(device->GetVulkanInstance()->GetFunctions().vkGetDeviceProcAddr(device->GetDevice(), "vkCmdCopyImage"));
    vk_blit_image_ = reinterpret_cast<PFN_vkCmdBlitImage>(device->GetVulkanInstance()->GetFunctions().vkGetDeviceProcAddr(device->GetDevice(), "vkCmdBlitImage"));

    if (!vk_copy_image_)
    {
      REXLOG_ERROR("[sst-gpu] no vkCmdCopyImage");
      return false;
    }

    for (uint32_t i = 0; i < kFramesInFlight; ++i)
    {
      VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
      pi.queueFamilyIndex = device->GetQueueFamilyGraphicsCompute();
      VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      ai.commandBufferCount = 1;
      VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;

      if (dfn.vkCreateCommandPool(device->GetDevice(), &pi, nullptr, &vk_pools_[i]) != VK_SUCCESS || (ai.commandPool = vk_pools_[i], dfn.vkAllocateCommandBuffers(device->GetDevice(), &ai, &vk_buffers_[i]) != VK_SUCCESS) || dfn.vkCreateFence(device->GetDevice(), &fi, nullptr, &vk_fences_[i]) != VK_SUCCESS)
      {
        REXLOG_ERROR("[sst-gpu] failed to create the Vulkan command buffers");
        return false;
      }
    }

    return true;
  }

  void SstCommandProcessor::ShutdownVulkan()
  {
    const auto *provider = static_cast<const rex::gpu::vulkan::VulkanProvider *>(driver().GetProvider());

    if (!provider || !provider->GetVulkanDevice())
      return;

    const auto *device = provider->GetVulkanDevice();
    const auto &dfn = device->GetFunctions();

    for (uint32_t i = 0; i < kFramesInFlight; ++i)
    {
      if (vk_fences_[i])
      {
        dfn.vkWaitForFences(device->GetDevice(), 1, &vk_fences_[i], VK_TRUE, UINT64_MAX);
        dfn.vkDestroyFence(device->GetDevice(), vk_fences_[i], nullptr);
      }

      if (vk_pools_[i])
        dfn.vkDestroyCommandPool(device->GetDevice(), vk_pools_[i], nullptr);

      vk_fences_[i] = VK_NULL_HANDLE;
      vk_pools_[i] = VK_NULL_HANDLE;
      vk_buffers_[i] = VK_NULL_HANDLE;
    }
  }

  bool SstCommandProcessor::RefreshVulkan(rex::gpu::Presenter::GuestOutputRefreshContext &context, VkImage native_frame, uint32_t width, uint32_t height, bool eight_bits)
  {
    using rex::gpu::vulkan::VulkanPresenter;
    auto &vk_context = static_cast<VulkanPresenter::VulkanGuestOutputRefreshContext &>(context);

    // Direct paint requires an initialized fallback image.
    if (native_frame && vk_context.HasImageBeenWritten() && sst::cvars::vk_direct_paint.Get() && rex::gpu::vulkan::SstDirectPaintReady())
    {
      rex::gpu::vulkan::SstSetDirectFrame(native_frame, eight_bits ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_UNDEFINED);
      context.SetIs8bpc(true);
      ++direct_paints_;
      return true;
    }

    const auto *device = static_cast<const rex::gpu::vulkan::VulkanProvider *>(driver().GetProvider())->GetVulkanDevice();
    const auto &dfn = device->GetFunctions();
    const uint32_t slot = uint32_t(present_frame_ % kFramesInFlight);

    const int64_t fence_start = Ticks();
    dfn.vkWaitForFences(device->GetDevice(), 1, &vk_fences_[slot], VK_TRUE, UINT64_MAX);
    const double fence_ms = double(Ticks() - fence_start) * 1000.0 / TicksPerSecond();
    split_fence_ms_ += fence_ms;
    split_fence_max_ = std::max(split_fence_max_, fence_ms);
    dfn.vkResetFences(device->GetDevice(), 1, &vk_fences_[slot]);
    dfn.vkResetCommandPool(device->GetDevice(), vk_pools_[slot], 0);
    VkCommandBuffer cb = vk_buffers_[slot];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dfn.vkBeginCommandBuffer(cb, &bi);

    // Transition guest output to copy destination from its internal or undefined layout
    const bool written = vk_context.HasImageBeenWritten();
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier to_dst = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_dst.srcAccessMask = written ? VulkanPresenter::kGuestOutputInternalAccessMask : 0;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = written ? VulkanPresenter::kGuestOutputInternalLayout : VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = vk_context.GetImage();
    to_dst.subresourceRange = all;
    dfn.vkCmdPipelineBarrier(cb, written ? VkPipelineStageFlags(VulkanPresenter::kGuestOutputInternalStageMask) : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_dst);

    if (native_frame && eight_bits && vk_blit_image_)
    {
      // Blit to convert between image formats
      VkImageBlit region = {};
      region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.srcOffsets[1] = region.dstOffsets[1] = {int32_t(width), int32_t(height), 1};
      vk_blit_image_(cb, native_frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk_context.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    }
    else if (native_frame)
    {
      // Renderer already transitioned the frame to copy source on this queue
      VkImageCopy region = {};
      region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.extent = {width, height, 1};
      vk_copy_image_(cb, native_frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk_context.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    else
    {
      VkClearColorValue clear;
      std::memcpy(clear.float32, kClearColor, sizeof(kClearColor));
      dfn.vkCmdClearColorImage(cb, vk_context.GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &all);
    }

    VkImageMemoryBarrier back = to_dst;
    back.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    back.dstAccessMask = VulkanPresenter::kGuestOutputInternalAccessMask;
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    back.newLayout = VulkanPresenter::kGuestOutputInternalLayout;
    dfn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VulkanPresenter::kGuestOutputInternalStageMask, 0, 0, nullptr, 0, nullptr, 1, &back);
    dfn.vkEndCommandBuffer(cb);

    // Use graphics queue 0, shared with the renderer and presenter
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    auto queue = device->AcquireQueue(device->GetQueueFamilyGraphicsCompute(), 0);
    const int64_t submit_start = Ticks();
    const VkResult result = dfn.vkQueueSubmit(queue.GetQueue(), 1, &si, vk_fences_[slot]);
    const double submit_ms = double(Ticks() - submit_start) * 1000.0 / TicksPerSecond();
    split_submit_ms_ += submit_ms;
    split_submit_max_ = std::max(split_submit_max_, submit_ms);

    if (result != VK_SUCCESS)
    {
      REXLOG_ERROR("[sst-gpu] Vulkan submit failed ({})", int32_t(result));
      return false;
    }

    context.SetIs8bpc(true);
    return true;
  }
#endif

  // Track swap timing relative to guest vblanks and IssueSwap duration
  void SstCommandProcessor::LogSwapPacing(int64_t start)
  {
    const double qpf = TicksPerSecond();

    if (const uint64_t ticks = driver().vblank_ticks())
    {
      const double phase = double(start - driver().last_vblank_time()) * 1000.0 / qpf;

      if (last_swap_ticks_)
      {
        ++swaps_;
        swaps_multi_vblank_ += ticks - last_swap_ticks_ >= 2;
        sst::android::late::Swap(ticks - last_swap_ticks_);
        phase_sum_ms_ += phase;
        phase_max_ms_ = std::max(phase_max_ms_, phase);
        swaps_late_phase_ += phase > 14.0;
      }

      last_swap_ticks_ = ticks;
    }

    const double ms = double(Ticks() - start) * 1000.0 / qpf;
    issue_sum_ms_ += ms;
    issue_max_ms_ = std::max(issue_max_ms_, ms);

    if (swaps_ < 600)
      return;

    REXLOG_INFO("[sst-gpu] swaps: {} ({} came 2+ vblanks after the previous one; game work after the vblank {:.2f} ms avg / {:.2f} max, {} over 14 ms); presenting {:.2f} ms avg / {:.2f} max", swaps_, swaps_multi_vblank_, phase_sum_ms_ / swaps_, phase_max_ms_, swaps_late_phase_, issue_sum_ms_ / swaps_, issue_max_ms_);
    swaps_ = swaps_multi_vblank_ = swaps_late_phase_ = 0;
    phase_sum_ms_ = phase_max_ms_ = issue_sum_ms_ = issue_max_ms_ = 0;
  }

  void SstCommandProcessor::IssueSwap(uint32_t, uint32_t, uint32_t)
  {
    rex::gpu::Presenter *presenter = driver().GetHostPresenter();

#if defined(_WIN32)
    if (!presenter || (!vulkan_ && !output_))
      return;
#else
    if (!presenter || (!vulkan_ && !metal_))
      return;
#endif

    ++frame_;
    const int64_t start = Ticks();

#if SST_DRIVER_VULKAN
    // Check for VSync setting changes
    if (vulkan_ && frame_ % 30 == 1)
      driver().SyncPresentMode();
#endif

#if SST_DRIVER_VULKAN
    if (present_threaded_ < 0)
    {
      present_threaded_ = vulkan_ && sst::cvars::vk_present_thread.Get() ? 1 : 0;
      REXLOG_INFO("[sst-gpu] presenting {}", present_threaded_ ? "on its own thread (sst_vk_present_thread)" : "on the guest's GPU thread");
    }
    if (present_threaded_ > 0)
    {
      // Direct painting requires the thread holding the frame.
      rex::gpu::XenosPresentation::SetDirectWhenIdle(sst::cvars::vk_direct_paint.Get());

      if (!present_thread_.joinable())
        present_thread_ = std::thread([this]
                                      { PresentThread(); });
      {
        std::lock_guard lock(present_mutex_);
        if (present_pending_)
          ++presents_coalesced_;
        present_pending_ = true;
      }
      present_cv_.notify_one();
      LogSwapPacing(start);
      return;
    }
#endif

    PresentFrame();
    driver().NotifySwap();
    LogSwapPacing(start);
  }

  void SstCommandProcessor::PresentThread()
  {
#if defined(__ANDROID__) || defined(__linux__)
    pthread_setname_np(pthread_self(), "sst-present");
#endif
    for (;;)
    {
      {
        std::unique_lock lock(present_mutex_);
        present_cv_.wait(lock, [this]
                         { return present_pending_ || present_quit_; });
        if (present_quit_)
          return;
        present_pending_ = false;
      }
      PresentFrame();
      // Only now is the frame there for the presenter's own thread: told at the swap, it could paint the one before again
      driver().NotifySwap();
    }
  }

  void SstCommandProcessor::StopPresentThread()
  {
    if (!present_thread_.joinable())
      return;
    {
      std::lock_guard lock(present_mutex_);
      present_quit_ = true;
    }
    present_cv_.notify_one();
    present_thread_.join();
  }

  void SstCommandProcessor::PresentFrame()
  {
    rex::gpu::Presenter *presenter = driver().GetHostPresenter();
    if (!presenter)
      return;
    ++present_frame_;
    const int64_t start = Ticks();

    // Acquire the latest native frame until its copy is submitted
    NativeFrame native = AcquireNativeFrame();

#if SST_DRIVER_VULKAN
    // vk_submit_thread: the frame's own submit reaches the queue before the copy below
    if (vulkan_ && native.image)
      sst::gfx::vulkan::FlushSubmits();
#endif
    const uint32_t width = native.image ? native.width : kOutputWidth, height = native.image ? native.height : kOutputHeight;
    const int64_t refresh_start = Ticks();
    const double frame_ms = double(refresh_start - start) * 1000.0 / TicksPerSecond();
    split_frame_ms_ += frame_ms;
    split_frame_max_ = std::max(split_frame_max_, frame_ms);
    double copy_ms = 0;

    if (present_frame_ == 1 || present_frame_ % 600 == 0)
      REXLOG_INFO("[sst-gpu] presented frame {} ({})", present_frame_, native.image ? "native renderer" : "placeholder");

#if SST_DRIVER_VULKAN
    // Update frame scaling each frame
    if (vulkan_ && native.image)
    {
      const bool fit = sst::cvars::vk_display_scaling.Get();
      rex::gpu::vulkan::SstSetFrameFit(fit ? width : 0, fit ? height : 0, fit ? native.aspect_x : 0, fit ? native.aspect_y : 0);
    }
#endif

    // Display the 16:9 frame at the selected aspect ratio, matching camera and UI
    presenter->RefreshGuestOutput(width, height, native.aspect_x, native.aspect_y, [&](rex::gpu::Presenter::GuestOutputRefreshContext &context) -> bool
                                  {
#if SST_DRIVER_METAL
                                    // Use the native frame from the shared queue, or clear to the placeholder color
                                    if (metal_)
                                    {
                                      auto &metal_context = static_cast<metal::MetalGuestOutputRefreshContext &>(context);
                                      return native.image ? metal_context.Copy(native.image) : metal_context.Clear(kClearColor);
                                    }
#endif
#if SST_DRIVER_VULKAN
                                    if (vulkan_)
                                    {
                                      const int64_t copy_start = Ticks();
                                      const bool ok = RefreshVulkan(context, reinterpret_cast<VkImage>(native.image), width, height, native.format == 28);
                                      copy_ms = double(Ticks() - copy_start) * 1000.0 / TicksPerSecond();
                                      return ok;
                                    }
#if defined(_WIN32)
                                    using rex::gpu::d3d12::D3D12Presenter;
                                    auto &d3d12_context = static_cast<D3D12Presenter::D3D12GuestOutputRefreshContext &>(context);
                                    ID3D12Resource *guest_output = d3d12_context.GetResourceUAVCapable();
                                    const uint32_t slot = uint32_t(present_frame_ % kFramesInFlight);

                                    if (!WaitForFrameSlot(slot))
                                      return false;

                                    ID3D12CommandAllocator *allocator = allocators_[slot].Get();
                                    allocator->Reset();
                                    command_list_->Reset(allocator, nullptr);

                                    // Use the native COPY_SOURCE frame or clear the placeholder
                                    ID3D12Resource *source = static_cast<ID3D12Resource *>(native.image);

                                    if (!source)
                                    {
                                      D3D12_RESOURCE_BARRIER to_rt = Transition(output_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                                      command_list_->ResourceBarrier(1, &to_rt);
                                      command_list_->ClearRenderTargetView(rtv_heap_->GetCPUDescriptorHandleForHeapStart(), kClearColor, 0, nullptr);
                                      D3D12_RESOURCE_BARRIER to_src = Transition(output_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
                                      command_list_->ResourceBarrier(1, &to_src);
                                      source = output_.Get();
                                    }

                                    // Copy to guest output and restore kGuestOutputInternalState
                                    D3D12_RESOURCE_BARRIER to_copy = Transition(guest_output, D3D12Presenter::kGuestOutputInternalState, D3D12_RESOURCE_STATE_COPY_DEST);
                                    command_list_->ResourceBarrier(1, &to_copy);

                                    D3D12_TEXTURE_COPY_LOCATION dst = {};
                                    dst.pResource = guest_output;
                                    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                                    D3D12_TEXTURE_COPY_LOCATION src = {};
                                    src.pResource = source;
                                    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                                    const D3D12_RESOURCE_DESC dst_desc = guest_output->GetDesc();
                                    const D3D12_RESOURCE_DESC src_desc = source->GetDesc();
                                    D3D12_BOX box = {0, 0, 0, uint32_t(std::min<uint64_t>(src_desc.Width, dst_desc.Width)), std::min<uint32_t>(src_desc.Height, dst_desc.Height), 1};
                                    command_list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);

                                    D3D12_RESOURCE_BARRIER back = Transition(guest_output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12Presenter::kGuestOutputInternalState);
                                    command_list_->ResourceBarrier(1, &back);
                                    command_list_->Close();

                                    // Submit on the provider's direct queue
                                    ID3D12CommandQueue *queue = static_cast<const rex::gpu::d3d12::D3D12Provider *>(driver().GetProvider())->GetDirectQueue();
                                    ID3D12CommandList *lists[] = {command_list_.Get()};
                                    queue->ExecuteCommandLists(1, lists);
                                    queue->Signal(fence_.Get(), ++fence_value_);
                                    slot_fence_values_[slot] = fence_value_;

                                    context.SetIs8bpc(true);
                                    return true;
#else
      return false;
#endif
#else
                                    return false;
#endif
                                  });

    // The presenter's share: RefreshGuestOutput minus the copy recorded above
    const double paint_ms = std::max(0.0, double(Ticks() - refresh_start) * 1000.0 / TicksPerSecond() - copy_ms);
    split_paint_ms_ += paint_ms;
    split_paint_max_ = std::max(split_paint_max_, paint_ms);

    // Release the frame for reuse after copy submission
    ReleaseNativeFrame(native);

    if (present_frame_ % 600 == 0)
    {
      uint32_t coalesced;
      {
        std::lock_guard lock(present_mutex_);
        coalesced = presents_coalesced_;
        presents_coalesced_ = 0;
      }
      REXLOG_INFO("[sst-gpu] presenting split, 600 presents (avg / max ms): getting the frame {:.2f} / {:.2f}, copy's fence wait {:.2f} / {:.2f}, copy's submit {:.2f} / {:.2f}, presenter (its submit, swapchain image, paint, present) {:.2f} / {:.2f}; swaps that replaced one not yet presented: {}; painted without the copy: {}", split_frame_ms_ / 600, split_frame_max_, split_fence_ms_ / 600, split_fence_max_, split_submit_ms_ / 600, split_submit_max_, split_paint_ms_ / 600, split_paint_max_, coalesced, std::exchange(direct_paints_, 0u));
      split_frame_ms_ = split_frame_max_ = split_fence_ms_ = split_fence_max_ = split_submit_ms_ = split_submit_max_ = split_paint_ms_ = split_paint_max_ = 0;
    }
  }
}