// Green Hill ring monitor effects (Settings > EXTRAS).
// WII/PS2 RING MONITORS: alternate between ring animation and static.
// REACTIVE RING MONITORS: play static when hit by the ball.
//
// PS2/Wii use a combined animation; Xbox 360 splits it into IDLE_1 and HIT_1.
// Swap clips when looping animations wrap, leaving one-shot animations unchanged.

#include "game/ring_monitor_fritz.h"
#include "menu/guest.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <atomic>
#include <cstring>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>

SST_CVAR(bool, ring_monitor_fritz, false, "WII/PS2 RING MONITORS: Green Hill's ring monitors fritz to static between their ring animations, as on the PS2 / Wii (Settings > EXTRAS)");
SST_CVAR(bool, reactive_ring_monitors, true, "REACTIVE RING MONITORS: a ball flying into one of Green Hill's ring monitors makes it fritz to static once (Settings > EXTRAS)");

extern "C" void __imp__sub_821DD218(PPCContext &__restrict, uint8_t *);

namespace
{
  using sst::menu::Load32;
  using sst::menu::Store32;

  constexpr uint32_t kTvRoot = 0x010D03AB;                            // lookup2("TV")
  constexpr uint32_t kBlueNoise = 0x99306919, kRingAnim = 0x98F9AF5F; // tv_screen_BlueNoise, tv_screen_RingAnim
  constexpr uint32_t kIdle = 0x71E35FD3, kHit = 0xE038484F;           // IDLE_1, HIT_1

  // Animation slot offsets (sub_821DD760 / sub_821DD218)
  constexpr uint32_t kClip = 60, kTime = 68, kLoops = 84;

  // Cached TV animation clip pairs
  constexpr int kPairs = 8;
  std::atomic<uint32_t> g_idle[kPairs], g_hit[kPairs];
  std::atomic<int> g_pairs{0};
  std::mutex g_mutex;
  std::atomic<int> g_logged{0};

  // Ball position and timestamp from court_collision.cpp
  std::mutex g_ball_mutex;
  float g_ball[3] = {};
  int64_t g_ball_ms = 0;

  // Per-TV collision and reaction state
  struct Tv
  {
    bool inside = false;
    int64_t reacted_ms = 0;
  };
  std::unordered_map<uint32_t, Tv> g_tvs; // Protected by g_mutex

  // TVBase bounding sphere in model space
  constexpr float kCentre[3] = {-0.080f, 4.187f, -0.779f};
  constexpr float kRadius = 6.36f;

  int64_t NowMs()
  {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }

  float F(uint8_t *base, uint32_t a)
  {
    const uint32_t bits = Load32(base, a);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
  }

  bool Ok(uint32_t a) { return a >= 0x10000u && a < 0xFFFF0000u; }

  // Identify Green Hill's TV model and retrieve its animation clips
  bool TvClips(uint8_t *base, uint32_t effect, uint32_t &idle, uint32_t &hit)
  {
    const uint32_t model = Load32(base, effect + 56);

    if (!Ok(model))
      return false;

    const uint32_t t = Load32(base, model + 24);

    if (!Ok(t) || Load32(base, t + 0x18) != kTvRoot || Load32(base, t + 0x1C) != 3)
      return false;

    const uint32_t nodes = Load32(base, t + 0x20);

    if (!Ok(nodes))
      return false;

    const uint32_t n1 = Load32(base, nodes + 4), n2 = Load32(base, nodes + 8);

    if (!Ok(n1) || !Ok(n2) || Load32(base, n1 + 0xC) != kBlueNoise || Load32(base, n2 + 0xC) != kRingAnim)
      return false;

    const uint32_t count = Load32(base, t + 0x70), clips = Load32(base, t + 0x74);
    idle = hit = 0;

    for (uint32_t i = 0; Ok(clips) && i < count && i < 16; ++i)
    {
      const uint32_t hash = Load32(base, clips + 12 * i + 8), clip = Load32(base, clips + 12 * i);

      if (hash == kIdle)
        idle = clip;
      else if (hash == kHit)
        hit = clip;
    }

    return idle && hit;
  }

  // Return the paired clip (0: not a TV clip)
  uint32_t Other(uint32_t clip)
  {
    const int n = g_pairs.load(std::memory_order_acquire);

    for (int i = 0; i < n; ++i)
    {
      if (g_idle[i].load(std::memory_order_relaxed) == clip)
        return g_hit[i].load(std::memory_order_relaxed);

      if (g_hit[i].load(std::memory_order_relaxed) == clip)
        return g_idle[i].load(std::memory_order_relaxed);
    }

    return 0;
  }

  bool IsHit(uint32_t clip)
  {
    const int n = g_pairs.load(std::memory_order_acquire);

    for (int i = 0; i < n; ++i)
      if (g_hit[i].load(std::memory_order_relaxed) == clip)
        return true;

    return false;
  }
}

void sst::game::fritz::OnAnimationStart(uint8_t *base, uint32_t effect, uint32_t clip)
{
  if (!clip || Other(clip))
    return;

  uint32_t idle = 0, hit = 0;

  if (!TvClips(base, effect, idle, hit) || (clip != idle && clip != hit))
    return;

  std::lock_guard lock(g_mutex);
  const int n = g_pairs.load(std::memory_order_relaxed);

  for (int i = 0; i < n; ++i)
    if (g_idle[i].load(std::memory_order_relaxed) == idle)
      return;

  // Reset the cache when full
  const int at = n < kPairs ? n : 0;
  g_idle[at].store(idle, std::memory_order_relaxed);
  g_hit[at].store(hit, std::memory_order_relaxed);
  g_pairs.store(n < kPairs ? n + 1 : 1, std::memory_order_release);
  REXLOG_INFO("[sst-fritz] Green Hill ring monitor clips: IDLE_1 {:08X}, HIT_1 {:08X} (effect {:08X})", idle, hit, effect);
}

void sst::game::fritz::OnBall(float x, float y, float z)
{
  std::lock_guard lock(g_ball_mutex);
  g_ball[0] = x;
  g_ball[1] = y;
  g_ball[2] = z;
  g_ball_ms = NowMs();
}

namespace
{
  // Play HIT_1 when the ball enters the TV's bounding sphere.
  // Root matrix at model +32 (row-major, translation in row 4).
  void React(uint8_t *base, uint32_t effect, uint32_t clip, uint32_t hit)
  {
    float ball[3];

    {
      std::lock_guard lock(g_ball_mutex);

      if (NowMs() - g_ball_ms > 100)
        return;

      std::memcpy(ball, g_ball, sizeof ball);
    }

    const uint32_t model = Load32(base, effect + 56);
    const uint32_t m = Ok(model) ? Load32(base, model + 32) : 0;

    if (!Ok(m))
      return;

    float centre[3], scale = 0;

    for (int k = 0; k < 3; ++k)
    {
      centre[k] = F(base, m + 48 + 4 * k);

      for (int r = 0; r < 3; ++r)
        centre[k] += kCentre[r] * F(base, m + 16 * r + 4 * k);
    }

    for (int k = 0; k < 3; ++k)
      scale += F(base, m + 4 * k) * F(base, m + 4 * k);

    scale = std::sqrt(scale);
    const float dx = ball[0] - centre[0], dy = ball[1] - centre[1], dz = ball[2] - centre[2];
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz), radius = kRadius * (scale > 0.01f ? scale : 1.0f);
    const int64_t now = NowMs();

    std::lock_guard lock(g_mutex);
    Tv &tv = g_tvs[effect];
    const bool inside = distance < radius;

    if (inside && !tv.inside && now - tv.reacted_ms > 1000 && Load32(base, effect + kClip) == clip)
    {
      tv.reacted_ms = now;
      Store32(base, effect + kClip, hit);
      Store32(base, effect + kTime, 0); // Reset animation time
      REXLOG_INFO("[sst-fritz] ball hit ring monitor {:08X} ({:.1f} from its centre): it fritzes (HIT_1)", effect, distance);
    }

    tv.inside = inside;
  }
}

// Effect update (vfunc +16): swap TV clips when animations wrap
extern "C" REX_FUNC(sub_821DD218)
{
  const uint32_t effect = ctx.r3.u32;
  const uint32_t clip = g_pairs.load(std::memory_order_relaxed) ? Load32(base, effect + kClip) : 0;
  uint32_t time_before = 0;

  if (clip)
    time_before = Load32(base, effect + kTime);

  __imp__sub_821DD218(ctx, base);

  if (!clip)
    return;

  const uint32_t other = Other(clip);

  if (!other || Load32(base, effect + kClip) != clip || Load32(base, effect + kLoops) == 0)
    return;

  // Check ball collisions while displaying the ring
  if (sst::cvars::reactive_ring_monitors.Get() && !IsHit(clip))
    React(base, effect, clip, other);

  if (Load32(base, effect + kClip) != clip)
    return; // Already reacted

  float before, after;
  const uint32_t time_after = Load32(base, effect + kTime);
  std::memcpy(&before, &time_before, 4);
  std::memcpy(&after, &time_after, 4);

  if (!(after < before))
    return; // Animation has not wrapped

  // With fritz disabled, only switch static back to the ring
  if (!sst::cvars::ring_monitor_fritz.Get() && !IsHit(clip))
    return;

  Store32(base, effect + kClip, other);

  if (g_logged.load(std::memory_order_relaxed) < 8)
  {
    g_logged.fetch_add(1, std::memory_order_relaxed);
    REXLOG_INFO("[sst-fritz] ring monitor {:08X}: {} -> {}", effect, IsHit(clip) ? "static" : "ring", IsHit(clip) ? "ring" : "static (HIT_1)");
  }
}