// VIDEO > THERMAL MODE: 0 OFF, 1 RESOLUTION, 2 30 FPS.
// Activates at sst_thermal_from (default: fair) and restores settings after 60 s below it.
// RESOLUTION caps output resolution (720p) and scene scale (100%) by default.

#include "perf/thermal.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

#include <algorithm>
#include <array>
#include <string>
#include <atomic>
#include <chrono>
#include <cstdint>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <objc/message.h>
#include <objc/runtime.h>
#define SST_THERMAL_STATE 1
#endif
#elif defined(__ANDROID__)
#include <dlfcn.h>
#define SST_THERMAL_STATE 1
#endif

SST_CVAR(int32_t, thermal_mode, 0, "VIDEO > THERMAL MODE (phones): 0 OFF, 1 RESOLUTION (the 3D scene's render scale lowered while the phone is hot), 2 30 FPS (while hot)");
SST_CVAR(int32_t, thermal_lines, 720, "THERMAL MODE RESOLUTION: the picture's resolution (lines) at most this while the phone is hot");
SST_CVAR(int32_t, thermal_from, 1, "THERMAL MODE: the thermal state it eases off from: 1 fair, 2 serious, 3 critical");
SST_CVAR(int32_t, thermal_scale, 100, "THERMAL MODE RESOLUTION: the 3D scene's render scale cap in percent while the phone is hot");
SST_CVAR(int32_t, thermal_cool_s, 60, "THERMAL MODE: seconds below sst_thermal_from before it stops easing off");

namespace sst::perf::thermal
{
  namespace
  {
    std::atomic<int> g_state{-1};
    std::atomic<int64_t> g_read_ms{-100000};
    std::atomic<bool> g_hot{false};
    std::atomic<int64_t> g_cool_since_ms{-1};

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int ReadState()
    {
#if defined(SST_THERMAL_STATE) && defined(__ANDROID__)
      using Acquire = void *(*)();
      using Status = int (*)(void *);
      static void *manager = []() -> void *
      {
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
        auto acquire = lib ? reinterpret_cast<Acquire>(dlsym(lib, "AThermal_acquireManager")) : nullptr;
        return acquire ? acquire() : nullptr;
      }();
      static Status status = manager ? reinterpret_cast<Status>(dlsym(dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD), "AThermal_getCurrentThermalStatus")) : nullptr;

      if (!status)
        return -1;

      const int s = status(manager);
      return s < 0 ? -1 : std::min(s, 3);
#elif defined(SST_THERMAL_STATE)
      using Msg = id (*)(id, SEL);
      id info = reinterpret_cast<Msg>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("NSProcessInfo")), sel_registerName("processInfo"));

      if (!info)
        return -1;

      return int(reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("thermalState")));
#else
      return -1;
#endif
    }

    // Update thermal state every 2 s
    void Update()
    {
      const int64_t now = NowMs();
      int64_t last = g_read_ms.load(std::memory_order_relaxed);

      if (now - last < 2000 || !g_read_ms.compare_exchange_strong(last, now, std::memory_order_relaxed))
        return;

      const int state = ReadState();
      const int was = g_state.exchange(state, std::memory_order_relaxed);
      const int mode = std::clamp(sst::cvars::thermal_mode.Get(), 0, 2);
      static const char *const kNames[] = {"nominal", "fair", "serious", "critical"};

      if (state != was && state >= 0 && state < 4)
        REXLOG_INFO("[sst-perf] thermal state {} (THERMAL MODE {})", kNames[state], std::array<const char *, 3>{"OFF", "RESOLUTION", "30 FPS"}[size_t(mode)]);

      if (!mode || state < 0)
      {
        g_hot.store(false, std::memory_order_relaxed);
        return;
      }

      if (state >= std::clamp(sst::cvars::thermal_from.Get(), 1, 3))
      {
        g_cool_since_ms.store(-1, std::memory_order_relaxed);

        if (!g_hot.exchange(true, std::memory_order_relaxed))
          REXLOG_INFO("[sst-perf] THERMAL MODE: the phone is warm ({}) - {}", kNames[std::min(state, 3)], mode == 1 ? std::format("the picture at most {} lines, the 3D scene at most {}%", sst::cvars::thermal_lines.Get(), sst::cvars::thermal_scale.Get()) : std::string("30 fps"));

        return;
      }

      if (!g_hot.load(std::memory_order_relaxed))
        return;

      int64_t since = g_cool_since_ms.load(std::memory_order_relaxed);

      if (since < 0)
        g_cool_since_ms.store(since = now, std::memory_order_relaxed);

      if (now - since >= int64_t(std::max(sst::cvars::thermal_cool_s.Get(), 0)) * 1000)
      {
        g_hot.store(false, std::memory_order_relaxed);
        REXLOG_INFO("[sst-perf] THERMAL MODE: cooled down ({} for {} s) - back to the VIDEO settings", kNames[state], (now - since) / 1000);
      }
    }
  }

  int State()
  {
    Update();
    return g_state.load(std::memory_order_relaxed);
  }

  int LinesCap()
  {
    Update();
    return g_hot.load(std::memory_order_relaxed) && sst::cvars::thermal_mode.Get() == 1 ? std::clamp(sst::cvars::thermal_lines.Get(), 360, 4320) : 1 << 20;
  }

  int SceneScaleCap()
  {
    Update();
    return g_hot.load(std::memory_order_relaxed) && sst::cvars::thermal_mode.Get() == 1 ? std::clamp(sst::cvars::thermal_scale.Get(), 25, 100) : 100;
  }

  bool Thirty()
  {
    Update();
    return g_hot.load(std::memory_order_relaxed) && sst::cvars::thermal_mode.Get() == 2;
  }
}