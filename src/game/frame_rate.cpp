// VIDEO > FPS LIMIT: game frame pacing.
//
// Game timing:
// - Logic runs at 60.001 Hz with 1-4 ticks per frame (sub_822C8ED8).
// - Each tick updates logic, UI, scripts, and input (sub_8213C118).
// - Rendering and swapping occur once per frame, normally every vblank or every two during intros/loading.
// - Frame-based updates include the frame counter, AI predictions, lighting transitions, camera cross-fades, and ambient sound.
// - At native 30 FPS, these updates run at half speed while logic remains at 60 Hz.
//
// FPS limit behavior:
// - 60 FPS: force single-vblank swaps, including intros/loading with sst_intro_60.
// - 30 FPS: render every two vblanks and synchronize frame-based updates with ticks.
// - Log frame pacing statistics every 10 seconds.

#include "perf/thermal.h"
#include "game/effects_reset.h"
#include "game/frame_rate.h"
#include "input/controls.h"
#include "menu/guest.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

SST_CVAR_DECLARE(int32_t, fps_limit);
SST_CVAR(bool, intro_60, true, "FPS LIMIT 60: what the game draws at 30 by its own choice (intros, loading) drawn at 60 too");

extern "C" void __imp__sub_8230E470(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8213C118(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822C8070(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822C8ED8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82123DA8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821A7668(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82198218(PPCContext &__restrict, uint8_t *);

namespace sst::frame_rate
{
  namespace
  {
    constexpr uint32_t kFrameCounter = 0x82645E9C;     // Drawn frame counter
    constexpr uint32_t kTransitionFrames = 0x82DB7F50; // Remaining lighting transition frames

    // Camera cross-fades during match transitions, advanced once per drawn frame.
    constexpr uint32_t kFadeCamera = 0x82DB8030; // Target camera (0: no fade)
    constexpr uint32_t kFadeLength = 0x82DB8034;
    constexpr uint32_t kFadeStep = 0x82DB8038; // 0: capture the old frame on the next draw
    constexpr uint32_t kFadeHold = 0x82DB803D; // Hold old frame

    thread_local int t_tick = 0;        // Active game tick
    thread_local int t_frame_ticks = 0; // Current frame's tick count
    std::atomic<uint32_t> g_used{1}, g_asked{1};
    std::atomic<bool> g_limit30{false}; // FPS Limit 30 or Thermal Mode set to FPS
    std::atomic<int> g_last_ticks{1};   // Last tick loop count
    std::atomic<uint64_t> g_frames{0}, g_ticks{0}, g_natives{0};
    std::atomic<uint64_t> g_spread[4]{};                                // Tick distribution per frame
    std::atomic<uint64_t> g_counter_extra{0};                           // Extra frame counter steps
    std::atomic<uint64_t> g_transition_steps{0}, g_transition_extra{0}; // Lighting transition steps
    std::atomic<uint64_t> g_fade_extra{0};                              // Extra camera cross-fade steps
    std::atomic<uint64_t> g_sound_extra{0};                             // Extra sound updates
    std::atomic<uint64_t> g_predictions{0};                             // AI ball path predictions

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Synchronize frame-based updates with ticks at forced 30 FPS
    bool TickSteps()
    {
      return g_used.load(std::memory_order_relaxed) > g_asked.load(std::memory_order_relaxed);
    }

    // Number of update steps for the current frame
    int StepsThisFrame()
    {
      return TickSteps() ? std::clamp(g_last_ticks.load(std::memory_order_relaxed), 1, 4) : 1;
    }

    // Keep cross-fade duration consistent between 30 and 60 FPS
    bool FadeTickSteps()
    {
      return g_limit30.load(std::memory_order_relaxed) && g_used.load(std::memory_order_relaxed) >= 2;
    }

    // Advance the cross-fade between ticks; the main loop handles the first step
    void StepCrossFade(uint8_t *base)
    {
      const uint32_t step = sst::menu::Load32(base, kFadeStep);

      if (!sst::menu::Load32(base, kFadeCamera) || !step || *sst::menu::GuestPtr(base, kFadeHold))
        return;

      const bool done = step + 1 >= sst::menu::Load32(base, kFadeLength);

      if (done)
        sst::menu::Store32(base, kFadeCamera, 0);

      sst::menu::Store32(base, kFadeStep, done ? 0 : step + 1);
      g_fade_extra.fetch_add(1, std::memory_order_relaxed);
    }

    void Report()
    {
      static int64_t s_last = 0;
      const int64_t now = NowMs();

      if (!s_last)
        s_last = now;

      if (now - s_last < 10000)
        return;

      s_last = now;
      const uint64_t frames = g_frames.exchange(0), ticks = g_ticks.exchange(0), natives = g_natives.exchange(0);
      uint64_t spread[4];

      for (int i = 0; i < 4; ++i)
        spread[i] = g_spread[i].exchange(0);

      REXLOG_INFO("[sst-gpu] frame pacing: the game drew {} frames, {} ticks ({:.2f} a frame; frames of 1/2/3/4 ticks: {}/{}/{}/{}), swaps every {} vblank(s) (it asked for {}), {} script natives", frames, ticks, frames ? double(ticks) / double(frames) : 0.0, spread[0], spread[1], spread[2],
                  spread[3], g_used.load(), g_asked.load(), natives);
      REXLOG_INFO("[sst-gpu] frame pacing: drawn-frame steps {} - frame counter +{} for ticks, fog/glare transition steps {} (+{}), camera cross-fade steps +{}, match sound steps +{}, ball path predictions {}", TickSteps() ? "follow the ticks" : "once a drawn frame", g_counter_extra.exchange(0),
                  g_transition_steps.exchange(0), g_transition_extra.exchange(0), g_fade_extra.exchange(0), g_sound_extra.exchange(0), g_predictions.exchange(0));
    }
  }

  bool InGameTick()
  {
    return t_tick > 0;
  }

  void NoteScriptNative()
  {
    g_natives.fetch_add(1, std::memory_order_relaxed);
  }

  int SwapInterval()
  {
    return int(g_used.load(std::memory_order_relaxed));
  }
}

using namespace sst::frame_rate;

// Track ticks per drawn frame
extern "C" REX_FUNC(sub_822C8ED8)
{
  t_frame_ticks = 0;
  __imp__sub_822C8ED8(ctx, base);
  const int n = t_frame_ticks;
  g_last_ticks.store(n, std::memory_order_relaxed);
  g_spread[std::clamp(n, 1, 4) - 1].fetch_add(1, std::memory_order_relaxed);
}

// Advance the frame counter for extra ticks at forced 30 FPS
extern "C" REX_FUNC(sub_8213C118)
{
  const bool extra_tick = t_frame_ticks++ > 0;

  if (extra_tick && TickSteps())
  {
    sst::menu::Store32(base, kFrameCounter, sst::menu::Load32(base, kFrameCounter) + 1);
    g_counter_extra.fetch_add(1, std::memory_order_relaxed);
  }

  if (extra_tick && FadeTickSteps())
    StepCrossFade(base);

  ++t_tick;
  g_ticks.fetch_add(1, std::memory_order_relaxed);
  sst::game::effects::OnTick(ctx, base); // Reset effects at tick start
  __imp__sub_8213C118(ctx, base);
  --t_tick;
}

// Synchronize lighting transitions with ticks
extern "C" REX_FUNC(sub_82123DA8)
{
  const int n = StepsThisFrame();

  for (int i = 0; i < n; ++i)
  {
    if (sst::menu::Load32(base, kTransitionFrames))
    {
      g_transition_steps.fetch_add(1, std::memory_order_relaxed);

      if (i)
        g_transition_extra.fetch_add(1, std::memory_order_relaxed);
    }
    else if (i)
    {
      break;
    }

    __imp__sub_82123DA8(ctx, base);
  }
}

// Synchronize ambient sound fades and countdown with ticks
extern "C" REX_FUNC(sub_821A7668)
{
  const uint32_t r3 = ctx.r3.u32;
  const int n = StepsThisFrame();

  for (int i = 0; i < n; ++i)
  {
    ctx.r3.u64 = r3;
    __imp__sub_821A7668(ctx, base);
  }

  if (n > 1)
    g_sound_extra.fetch_add(n - 1, std::memory_order_relaxed);
}

// Track AI ball path predictions
extern "C" REX_FUNC(sub_82198218)
{
  g_predictions.fetch_add(1, std::memory_order_relaxed);
  __imp__sub_82198218(ctx, base);
}

// Track completed frames
extern "C" REX_FUNC(sub_822C8070)
{
  g_frames.fetch_add(1, std::memory_order_relaxed);
  Report();
  __imp__sub_822C8070(ctx, base);
}

// Adjust swap interval based on FPS limit
extern "C" REX_FUNC(sub_8230E470)
{
  const uint32_t arg = ctx.r3.u32, asked_raw = (arg >> 8) & 0xF, asked = asked_raw ? asked_raw : 1;
  const bool limit30 = sst::cvars::fps_limit.Get() <= 30 || sst::perf::thermal::Thirty(); // Limit FPS when hot
  uint32_t used = asked;
  g_limit30.store(limit30, std::memory_order_relaxed);

  if (limit30)
    used = std::max(used, 2u);
  else if (sst::cvars::intro_60.Get())
    used = 1;

  if (used != asked)
    ctx.r3.u64 = (arg & ~0xF00u) | (used << 8);

  const uint32_t prev_used = g_used.exchange(used, std::memory_order_relaxed), prev_asked = g_asked.exchange(asked, std::memory_order_relaxed);
  static std::atomic<int> s_logged{0};

  if ((prev_used != used || prev_asked != asked) && s_logged.fetch_add(1, std::memory_order_relaxed) < 60)
    REXLOG_INFO("[sst-gpu] the game's swaps: every {} vblank(s) (FPS LIMIT {}; the game asked for {}){}{}", used, limit30 ? 30 : 60, asked, sst::input::InMatch() ? ", in a match" : "",
                used > asked ? " - its drawn-frame steps follow the ticks" : "");

  __imp__sub_8230E470(ctx, base);
}