// The cameras project with a vertical FOV and a 16/9 aspect: the three perspective builders are hooked to use the chosen aspect (Hor+), and the 16/9 constant at kCameraAspectConstant (also used for shadow coverage) is changed too.

#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/menu_internal.h"
#include "menu/video_settings.h"

#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <set>
#include <unordered_map>

#include <format>

SST_CVAR_DECLARE(bool, touch_diagnostics);

namespace sst::menu
{
  namespace
  {
    constexpr float k16By9 = 16.0f / 9.0f;
    constexpr float kAspectValues[5] = {4.0f / 3.0f, k16By9, 1.6f, 21.0f / 9.0f, 32.0f / 9.0f};
    constexpr const char *kAspectNames[5] = {"4:3", "16:9", "16:10", "21:9", "32:9"};

    // The 16/9 the cameras are set up from, in the xex's read-only data
    constexpr uint32_t kCameraAspectConstant = 0x82108440;

    std::atomic<float> g_camera_aspect{k16By9};
    std::mutex g_mutex;

    // Writes `value` over the constant (its page is opened for writing briefly)
    void WriteAspectConstant(uint8_t *base, float value)
    {
      const uint32_t bits = std::bit_cast<uint32_t>(value);

      if (Load32(base, kCameraAspectConstant) == bits)
        return;

      auto *memory = sst::GuestSpace();
      auto *heap = memory ? memory->LookupHeap(kCameraAspectConstant) : nullptr;
      const uint32_t page = kCameraAspectConstant & ~0xFFFu;
      uint32_t old_protect = 0;

      if (!heap || !heap->Protect(page, 0x1000, rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, &old_protect))
      {
        static bool warned = false;

        if (!warned)
          REXLOG_WARN("[sst-menu] camera aspect constant: could not unprotect {:08X}", page);

        warned = true;
        return;
      }

      Store32(base, kCameraAspectConstant, bits);
      heap->Protect(page, 0x1000, old_protect);
    }

    // Each (builder, caller, aspect, far plane) is logged once, to find cameras that don't follow the wide aspect
    void LogBuilder(uint32_t builder, uint32_t caller, double aspect, double replaced, double fov, double near_plane, double far_plane)
    {
      static std::mutex mutex;
      static std::set<uint64_t> seen;
      const uint64_t key = (uint64_t(caller) << 32) ^ uint64_t(builder) ^ uint64_t(std::llround(aspect * 10000.0)) ^ (uint64_t(std::llround(std::fabs(far_plane))) << 20);
      std::lock_guard lock(mutex);

      if (seen.size() > 512 || !seen.insert(key).second)
        return;

      REXLOG_INFO("[sst-menu] camera: builder {:08X} from {:08X} aspect {:.4f}{} (f1 {:.4f}, f3 {:.3f}, f4 {:.1f})", builder, caller, aspect, replaced != aspect ? std::format(" -> {:.4f}", replaced) : std::string(), fov, near_plane, far_plane);
    }

    // Touch: match cutscenes from the cameras. Match camera: builder 8231F950 from 82134F10 / 82137418, near 1; celebrations: near 5; replays from 821E6404, 8224512C, 82245C5C, 822458D4, 82134FAC. Built within 250 ms: pad hides, a tap skips (A)
    constexpr uint32_t kMatchCameraBuilder = 0x8231F950;
    constexpr uint32_t kCutsceneCallers[] = {0x821E6404, 0x8224512C, 0x82245C5C, 0x822458D4, 0x82134FAC};
    std::atomic<int64_t> g_cut_ms{0};
    std::atomic<bool> g_cut_on{false};

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void WatchCutscene(uint32_t builder, uint32_t caller, double near_plane, double fov)
    {
      if (!sst::input::touch::Supported() || !sst::cvars::touch_diagnostics.Get())
        return; // (diagnostics only: the cutscenes come from the HUD, touch_menus.cpp)

      // Diagnostics: every build in a match, each (caller, near, fov) at most once a second
      if (sst::input::InMatch())
      {
        static std::mutex s_mutex;
        static std::unordered_map<uint64_t, int64_t> s_seen;
        static int s_logged = 0;
        const uint64_t key = (uint64_t(caller) << 32) ^ uint64_t(std::llround(near_plane * 10));
        const int64_t t = NowMs();
        std::lock_guard lock(s_mutex);

        if (s_logged < 4000 && t - s_seen[key] > 1000)
        {
          s_seen[key] = t;
          ++s_logged;
          REXLOG_INFO("[sst-cam] build {:08X} from {:08X} fov {:.4f} near {:.1f}", builder, caller, fov, near_plane);
        }
      }

      const int64_t now = NowMs();
      const bool match_camera = builder == kMatchCameraBuilder && (caller == 0x82134F10 || caller == 0x82137418);
      bool cut = match_camera && near_plane >= 4.0;

      for (uint32_t c : kCutsceneCallers)
        cut = cut || caller == c;

      if (cut && sst::input::InMatch())
        g_cut_ms.store(now, std::memory_order_relaxed);

      const bool on = sst::input::InMatch() && now - g_cut_ms.load(std::memory_order_relaxed) < 250;

      // These builds come only when a camera starts, not every frame: logged only, touch_menus decides from the HUD's globals
      if (g_cut_on.exchange(on) != on && on)
        REXLOG_INFO("[sst-touch] cutscene camera (camera {:08X} from {:08X}, near {:.1f})", builder, caller, near_plane);
    }

    // A perspective builder's arguments: f1 vertical FOV, f2 aspect, f3 near, f4 far. 16:9 becomes the chosen aspect (other values, e.g. split views, left alone)
    void FixCameraAspect(PPCContext &ctx, uint32_t builder)
    {
      WatchCutscene(builder, uint32_t(ctx.lr), ctx.f3.f64, ctx.f1.f64);

      const double aspect = ctx.f2.f64;

      if (std::fabs(aspect - 16.0 / 9.0) < 0.002)
        ctx.f2.f64 = double(g_camera_aspect.load());

      LogBuilder(builder, uint32_t(ctx.lr), aspect, ctx.f2.f64, ctx.f1.f64, ctx.f3.f64, ctx.f4.f64);
    }
  }

  float CameraAspect() { return g_camera_aspect.load(); }

  void ApplyCameraAspect(uint8_t *base)
  {
    std::lock_guard lock(g_mutex);

    // The aspect ratio the game started with (a new one waits for the restart). 4:3 runs as the game's own 4:3 mode (cameras already 4:3)
    const int v = std::clamp(video::Boot().aspect, 0, 4);
    const float want = v == 0 ? k16By9 : video::AspectValue(v);

    if (g_camera_aspect.exchange(want) != want)
      REXLOG_INFO("[sst-menu] camera aspect {:.4f} ({}{})", want, video::kPhone ? "the screen's" : kAspectNames[v], v == 0 ? ", game's 4:3 mode" : "");

    if (base)
      WriteAspectConstant(base, want);
  }
}

// Perspective matrix builders
extern "C" void __imp__sub_8231F950(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822C2480(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821227C0(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_8231F950)
{
  sst::menu::FixCameraAspect(ctx, 0x8231F950);
  __imp__sub_8231F950(ctx, base);
}

extern "C" REX_FUNC(sub_822C2480)
{
  sst::menu::FixCameraAspect(ctx, 0x822C2480);
  __imp__sub_822C2480(ctx, base);
}

extern "C" REX_FUNC(sub_821227C0)
{
  sst::menu::FixCameraAspect(ctx, 0x821227C0);
  __imp__sub_821227C0(ctx, base);
}