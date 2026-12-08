// Fix lingering particle effects from the original game:
// - Ball hit stars during celebrations and replays.
// - Sonic mission ring sparkles and flying rings after retry.
//
// Particle layout:
// - System (sub_82129818): +12 settings, +16 live count, +20 particles (64 bytes: position, velocity, +32/+34 life/step), +24 accumulator, +28 draw record, +48 emitting byte.
// - Update (sub_82129B18): ages particles and emits at the configured rate; loops emit indefinitely.
// - Effect (0x82101344, sub_821DD0A8): +56 model instance; Play (sub_821DDAD8) sets +108 bit 0 and emission flags, Stop (sub_821DDBD0) clears them.
// - Scene transitions do not clear particles or emission.
//
// Reset particle counts, accumulators and recent emission at game ends and replay/celebration transitions.
//
// Handle lingering effects on the next game tick; track their lifetime and validate vtables before Stop.

#include "game/effects_reset.h"
#include "game/ring_monitor_fritz.h"
#include "input/controls.h"
#include "menu/guest.h"
#include "menu/touch_menus.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <format>

SST_CVAR(bool, effects_reset, true, "Particle effects end with what they belong to: a match's hit stars before its celebration / replay, a mission's effects before its retry (a bug of the original game)");

extern "C" void __imp__sub_82129818(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82129B18(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822DFEA8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821DDAD8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821DD180(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821DD0A8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821DD760(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82126150(PPCContext &__restrict, uint8_t *);
extern "C" void sub_821DDBD0(PPCContext &__restrict, uint8_t *); // Effect Stop
extern "C" void __imp__sub_8222D1F8(PPCContext &__restrict, uint8_t *);

namespace
{
  using sst::menu::Load32;
  using sst::menu::Store32;

  int64_t NowMs()
  {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }

  struct System
  {
    uint32_t epoch = 0; // Last reset or creation epoch
    uint32_t plays = 0; // Effect play count
    int64_t played_ms = 0; // Last play time
    uint32_t caller = 0; // Last Play caller
  };

  std::mutex g_mutex;
  std::unordered_map<uint32_t, System> g_systems; // By guest address (g_mutex)
  uint32_t g_epoch = 1; // g_mutex
  uint32_t g_stop_epoch = 0; // Last reset stopping emission (g_mutex)
  int64_t g_epoch_ms = 0, g_stop_ms = 0; // g_mutex
  const char *g_why = ""; // g_mutex
  int g_killed = 0, g_particles = 0, g_stopped = 0; // Reset counters (g_mutex)
  int64_t g_report_ms = 0; // g_mutex

  // Track effects by address until destruction
  struct Effect
  {
    int64_t played_ms = 0;
    uint32_t plays = 0;
    uint32_t caller = 0; // Last Play return address
    uint32_t plays_since_reset = 0;
    uint32_t vtable = 0; // Vtable at Play (0x82101344 or derived)

    // Track construction and poll playing state for effects started without Play
    char name[32] = {};
    int64_t on_ms = 0; // Playing since Play or first observed tick
    bool was_on = false;

    // Last animation start (sub_821DD760); hide models until the next hit
    int64_t anim_ms = 0;
    bool hidden = false;
    std::vector<uint32_t> hidden_models;
  };

  std::unordered_map<uint32_t, Effect> g_effects; // g_mutex
  uint32_t g_stop_pending = 0; // Reset to process next tick (0: none, g_mutex)
  bool g_stop_pending_end = false; // Game end vs. replay/celebration (g_mutex)
  int64_t g_followup_ms = 0; // Follow-up play log time (g_mutex)
  bool g_cut_pending = false; // Pending replay/celebration reset (g_mutex)
  int64_t g_cut_ms = 0; // Cutscene reset time (g_mutex)

  // Hidden star models (g_mutex) and lock-free count for drawing
  std::unordered_set<uint32_t> g_hidden_models;
  std::atomic<int> g_hidden_count{0};

  // Ball and racket hit effects
  bool HitEffect(const char *name)
  {
    return std::strcmp(name, "Ball Hit Stars") == 0 || std::strcmp(name, "Ball Impact") == 0 || std::strcmp(name, "Ball Mark") == 0 || std::strncmp(name, "Racket_Impact_Flash", 19) == 0;
  }

  constexpr uint32_t kEffectFlags = 108;
  constexpr int64_t kCutsceneRecentMs = 8000;

  constexpr uint32_t kCount = 16, kAccumulator = 24, kEmitting = 48;
  constexpr int64_t kRecentMs = 15000;

  // Reset outdated systems during update or draw (g_mutex held)
  void Apply(uint8_t *base, uint32_t ps, bool known_only)
  {
    auto it = g_systems.find(ps);

    if (it == g_systems.end())
    {
      if (!known_only)
        g_systems[ps].epoch = g_epoch;

      return;
    }

    System &s = it->second;

    if (s.epoch >= g_epoch)
      return;

    const uint32_t last = s.epoch;
    s.epoch = g_epoch;

    // Systems played after the reset are already current
    const uint32_t live = Load32(base, ps + kCount);

    if (live)
    {
      ++g_killed;
      g_particles += int(live);
      Store32(base, ps + kCount, 0);
    }

    Store32(base, ps + kAccumulator, 0); // 0.0f

    // Stop recent emission, including systems played within 8 s of a cutscene reset
    const bool end_stop = g_stop_epoch > last && s.played_ms && (s.plays >= 2 || g_stop_ms - s.played_ms < kRecentMs);
    const bool cut_stop = s.played_ms && g_epoch_ms - s.played_ms < kCutsceneRecentMs;

    if (end_stop || cut_stop)
    {
      uint8_t *emitting = sst::menu::GuestPtr(base, ps + kEmitting);

      if (*emitting)
      {
        *emitting = 0;
        ++g_stopped;
      }
    }

    if (NowMs() - g_report_ms > 1000 && (g_killed || g_stopped))
    {
      g_report_ms = NowMs();
      REXLOG_INFO("[sst-effects] reset ({}): {} particle systems cleared ({} particles), {} stopped emitting", g_why, g_killed, g_particles, g_stopped);
    }
  }

  // Iterate an effect's model particle systems
  template <typename F>
  void ForEachSystem(uint8_t *base, uint32_t effect, F &&f)
  {
    uint32_t model = Load32(base, effect + 56);

    for (int m = 0; model && m < 16; ++m)
    {
      const uint32_t tmpl = Load32(base, model + 24);
      const uint32_t array = Load32(base, model + 56);
      const int32_t n = tmpl ? int32_t(Load32(base, tmpl + 92)) : 0;

      for (int32_t i = 0; array && i < n && i < 64; ++i)
        if (const uint32_t ps = Load32(base, array + 4 * i))
          f(ps);

      model = Load32(base, model + 52);
    }
  }

  // Hide star models (+56, linked by +52) and clear particles without stopping animation (g_mutex held)
  // Show again on animation restart (sub_821DD760), clearing old particles.
  void ClearParticles(uint8_t *base, uint32_t effect)
  {
    ForEachSystem(base, effect, [&](uint32_t ps)
    {
      Store32(base, ps + kCount, 0);
      Store32(base, ps + kAccumulator, 0);
    });
  }

  void Show(uint8_t *base, uint32_t address, Effect &e, bool clear)
  {
    if (!e.hidden)
      return;

    for (uint32_t m : e.hidden_models)
      g_hidden_models.erase(m);

    e.hidden_models.clear();
    e.hidden = false;
    g_hidden_count.store(int(g_hidden_models.size()));

    if (clear)
      ClearParticles(base, address);
  }

  void Hide(uint8_t *base, uint32_t address, Effect &e)
  {
    Show(base, address, e, false);
    uint32_t model = Load32(base, address + 56);

    for (int m = 0; model && m < 16; ++m)
    {
      e.hidden_models.push_back(model);
      g_hidden_models.insert(model);
      model = Load32(base, model + 52);
    }

    e.hidden = true;
    g_hidden_count.store(int(g_hidden_models.size()));
    ClearParticles(base, address);
  }

  bool IsStars(const Effect &e)
  {
    return std::strcmp(e.name, "Ball Hit Stars") == 0;
  }

  // Poll replay/celebration script globals
  void PollMatch(uint8_t *base)
  {
    static int64_t s_last = 0;
    static uint32_t s_replay = 0, s_celebration = 0;
    const int64_t now = NowMs();

    if (now - s_last < 15) // Keep resets close to cutscene start
      return;

    s_last = now;

    if (!sst::input::InMatch())
    {
      s_replay = s_celebration = 0;
      return;
    }

    uint32_t replay = 0, celebration = 0;
    sst::menu::touch_menus::ReadScriptGlobal(base, 0xDD36A5D7u, replay);
    sst::menu::touch_menus::ReadScriptGlobal(base, 0x6717F08Eu, celebration);

    if (replay && !s_replay)
      sst::game::effects::Reset(false, "a replay starts");
    else if (celebration && !s_celebration)
      sst::game::effects::Reset(false, "a celebration starts");
    else if ((s_replay && !replay) || (s_celebration && !celebration))
      sst::game::effects::Reset(false, "a replay / celebration ends"); // Clear replay stars before returning to play

    s_replay = replay;
    s_celebration = celebration;
  }
}

void sst::game::effects::Reset(bool stop_recent, const char *why)
{
  if (!sst::cvars::effects_reset.Get())
    return;

  std::lock_guard lock(g_mutex);

  // Queue cutscene reset for hit effects only, not superstar effects
  if (!stop_recent)
  {
    g_cut_pending = true;
    g_cut_ms = NowMs();
    g_why = why;
    REXLOG_INFO("[sst-effects] reset: {}", why);
    return;
  }

  ++g_epoch;
  g_epoch_ms = NowMs();
  g_why = why;
  g_killed = g_particles = g_stopped = 0;
  g_report_ms = 0;

  if (stop_recent)
  {
    g_stop_epoch = g_epoch;
    g_stop_ms = g_epoch_ms;
  }

  g_stop_pending = g_epoch;
  g_stop_pending_end = stop_recent;

  // Clear hidden models on scene changes to avoid reused addresses
  if (std::strcmp(why, "a loading screen") == 0)
  {
    for (auto &[address, e] : g_effects)
      if (e.hidden)
      {
        for (uint32_t m : e.hidden_models)
          g_hidden_models.erase(m);

        e.hidden_models.clear();
        e.hidden = false;
      }

    g_hidden_models.clear();
    g_hidden_count.store(0);
  }

  for (auto &[address, e] : g_effects)
    e.plays_since_reset = 0;

  REXLOG_INFO("[sst-effects] reset: {}{}", why, stop_recent ? " (recent effects stop emitting)" : "");
}

// Register a new particle system at the current epoch
extern "C" REX_FUNC(sub_82129818)
{
  const uint32_t ps = ctx.r3.u32;
  __imp__sub_82129818(ctx, base);

  std::lock_guard lock(g_mutex);
  g_systems[ps] = System{g_epoch, 0, 0};
}

// Track Play and mark its systems current
extern "C" REX_FUNC(sub_821DDAD8)
{
  const uint32_t effect = ctx.r3.u32;

  {
    std::lock_guard lock(g_mutex);
    const int64_t now = NowMs();

    ForEachSystem(base, effect, [&](uint32_t ps)
    {
      System &s = g_systems[ps];
      s.epoch = g_epoch;
      ++s.plays;
      s.played_ms = now;
      s.caller = uint32_t(ctx.lr);
    });

    Effect &e = g_effects[effect];
    Show(base, effect, e, true);
    e.on_ms = now;
    e.was_on = true;
    e.played_ms = now;
    ++e.plays;
    ++e.plays_since_reset;
    e.caller = uint32_t(ctx.lr);
    e.vtable = Load32(base, effect);
  }

  __imp__sub_821DDAD8(ctx, base);
}

// Particle system update hook
extern "C" REX_FUNC(sub_82129B18)
{
  if (sst::cvars::effects_reset.Get())
  {
    PollMatch(base);
    std::lock_guard lock(g_mutex);
    Apply(base, ctx.r3.u32, false);
  }

  __imp__sub_82129B18(ctx, base);
}

// Particle draw hook (r3: draw record, +0: system)
extern "C" REX_FUNC(sub_822DFEA8)
{
  if (sst::cvars::effects_reset.Get() && ctx.r3.u32)
  {
    std::lock_guard lock(g_mutex);
    Apply(base, Load32(base, ctx.r3.u32), true);
  }

  __imp__sub_822DFEA8(ctx, base);
}

// Effect constructor (r3: this, r4: name); sets +108 bit 0
extern "C" REX_FUNC(sub_821DD0A8)
{
  const uint32_t effect = ctx.r3.u32;
  __imp__sub_821DD0A8(ctx, base);

  std::lock_guard lock(g_mutex);
  Effect e;
  e.on_ms = NowMs();
  e.was_on = (Load32(base, effect + kEffectFlags) & 1) != 0;

  for (uint32_t i = 0; i < 31; ++i)
  {
    const char c = char(*sst::menu::GuestPtr(base, effect + 24 + i));
    e.name[i] = c;

    if (!c)
      break;
  }

  g_effects[effect] = e; // Capture vtable next tick after derived construction
}

// Animation start (r3: effect); restore hidden models
extern "C" REX_FUNC(sub_821DD760)
{
  {
    std::lock_guard lock(g_mutex);

    if (auto it = g_effects.find(ctx.r3.u32); it != g_effects.end())
    {
      it->second.anim_ms = NowMs();
      Show(base, ctx.r3.u32, it->second, true); // Restore stars without old particles
    }
  }

  // Track Green Hill ring monitor clips (ring_monitor_fritz.cpp)
  sst::game::fritz::OnAnimationStart(base, ctx.r3.u32, ctx.r4.u32);

  __imp__sub_821DD760(ctx, base);
}

// Model draw hook (r3: model); skip hidden stars
extern "C" REX_FUNC(sub_82126150)
{
  if (g_hidden_count.load(std::memory_order_relaxed) > 0)
  {
    std::lock_guard lock(g_mutex);

    if (g_hidden_models.count(ctx.r3.u32))
      return;
  }

  __imp__sub_82126150(ctx, base);
}

// Remove destroyed effects
extern "C" REX_FUNC(sub_821DD180)
{
  {
    std::lock_guard lock(g_mutex);

    if (auto it = g_effects.find(ctx.r3.u32); it != g_effects.end())
    {
      Show(base, ctx.r3.u32, it->second, false);
      g_effects.erase(it);
    }
  }

  __imp__sub_821DD180(ctx, base);
}

// Process pending Stops and follow-up logs at game tick (frame_rate.cpp)
void sst::game::effects::OnTick(PPCContext &ctx, uint8_t *base)
{
  if (!sst::cvars::effects_reset.Get())
    return;

  std::vector<std::pair<uint32_t, uint32_t>> stop; // Effect and caller
  const int64_t now = NowMs();

  std::vector<std::string> stopped_names;

  {
    std::lock_guard lock(g_mutex);

    // Update playing state and remove invalid effects
    for (auto it = g_effects.begin(); it != g_effects.end();)
    {
      Effect &e = it->second;
      const uint32_t vtable = Load32(base, it->first);

      if (!e.vtable)
        e.vtable = vtable;
      else if (vtable != e.vtable)
      {
        Show(base, it->first, e, false);
        it = g_effects.erase(it);
        continue;
      }

      // Unhide stars if their model addresses were reused
      if (e.hidden && (e.hidden_models.empty() || Load32(base, it->first + 56) != e.hidden_models.front()))
        Show(base, it->first, e, false);

      const bool on = (Load32(base, it->first + kEffectFlags) & 1) != 0;

      if (on && !e.was_on)
        e.on_ms = now;

      e.was_on = on;
      ++it;
    }

    if (g_followup_ms && now >= g_followup_ms)
    {
      g_followup_ms = 0;
      std::unordered_map<uint32_t, std::pair<int, uint32_t>> by_caller; // Caller -> effects, plays

      for (const auto &[address, e] : g_effects)
        if (e.plays_since_reset)
        {
          auto &c = by_caller[e.caller];
          ++c.first;
          c.second += e.plays_since_reset;
        }

      std::string list;

      for (const auto &[caller, c] : by_caller)
        list += std::format(" {:08X}: {} effects, {} plays;", caller, c.first, c.second);

      REXLOG_INFO("[sst-effects] played since the reset ({}), by the code that played them:{}", g_why, list.empty() ? " none" : list);

      // Log effects still playing from before reset
      std::unordered_map<uint32_t, int> old_by_caller;

      std::unordered_map<std::string, int> old_by_name;

      for (const auto &[address, e] : g_effects)
        if (e.was_on && e.on_ms < g_epoch_ms)
          ++old_by_name[std::format("{} ({:08X})", e.name, e.caller)];

      std::string old;

      for (const auto &[name, n] : old_by_name)
        old += std::format(" \"{}\" x{}", name, n);

      REXLOG_INFO("[sst-effects] playing since before the reset ({}):{}", g_why, old.empty() ? " none" : old);
    }

    // Cutscene reset: stop hit effects from the last 8 s and hide stars until the next hit
    if (g_cut_pending)
    {
      g_cut_pending = false;
      std::unordered_map<std::string, int> done;

      for (auto &[address, e] : g_effects)
      {
        if (!e.vtable || Load32(base, address) != e.vtable || !HitEffect(e.name) || !(Load32(base, address + kEffectFlags) & 1))
          continue;

        if (IsStars(e))
        {
          if (!e.anim_ms || e.anim_ms > g_cut_ms || g_cut_ms - e.anim_ms >= kCutsceneRecentMs)
            continue;

          Hide(base, address, e);
          ++done[std::string("hidden: ") + e.name];
        }
        else if (e.on_ms <= g_cut_ms && g_cut_ms - e.on_ms < kCutsceneRecentMs)
        {
          stop.emplace_back(address, e.caller);
          stopped_names.emplace_back(e.name);
        }
      }

      for (const auto &[n, k] : done)
        stopped_names.emplace_back(n);

      g_followup_ms = now + 1000;
    }

    if (g_stop_pending)
    {
      const int64_t reset_ms = g_epoch_ms;
      const bool end = g_stop_pending_end;
      g_stop_pending = 0;

      for (auto it = g_effects.begin(); it != g_effects.end();)
      {
        const uint32_t address = it->first;
        const Effect &e = it->second;

        // Remove freed or reused effects
        if (sst::menu::Load32(base, address) != e.vtable || !e.vtable)
        {
          Show(base, address, it->second, false);
          it = g_effects.erase(it);
          continue;
        }

        const bool playing = (sst::menu::Load32(base, address + kEffectFlags) & 1) != 0;
        
        // Use observed playing time, even without Play
        const bool before = e.on_ms < reset_ms; // Compare against reset time to catch lingering hit stars
        const bool recent = end ? (reset_ms - e.on_ms < kRecentMs || e.plays >= 2) : reset_ms - e.on_ms < kCutsceneRecentMs;

        // Hide stars rather than stopping them
        if (IsStars(e))
        {
          if (playing && e.anim_ms && e.anim_ms <= reset_ms && reset_ms - e.anim_ms < kRecentMs)
          {
            Hide(base, address, it->second);
            stopped_names.emplace_back(std::string("hidden: ") + e.name);
          }
        }
        // Stop only explicitly played effects; preserve scene effects
        else if (playing && before && recent && e.plays > 0)
        {
          stop.emplace_back(address, e.caller);
          stopped_names.emplace_back(e.name);
        }
        ++it;
      }

      g_followup_ms = now + (end ? 3000 : 1000); // Log after 3 s for game ends or 1 s for cutscenes
    }
  }

  std::unordered_map<uint32_t, int> by_caller;

  for (const auto &[effect, caller] : stop)
  {
    PPCContext c = ctx;
    c.r3.u64 = effect;
    sub_821DDBD0(c, base);
    ++by_caller[caller];
  }

  if (!stop.empty() || !stopped_names.empty())
  {
    std::string list;

    for (const auto &[caller, n] : by_caller)
      list += std::format(" {:08X} x{}", caller, n);

    std::unordered_map<std::string, int> by_name;

    for (const auto &n : stopped_names)
      ++by_name[n];

    std::string names;

    for (const auto &[n, k] : by_name)
      names += std::format(" \"{}\" x{}", n, k);

    REXLOG_INFO("[sst-effects] {} effects still playing stopped (played by:{}; named:{})", stop.size(), list, names);
  }
}

// Sonic ring update (r3: player): ground flying rings on the first update after a game-end reset.
// 10 slots at +404, 44 bytes each: +0 effect, +4 place, +28 time, +40 flying flag.
extern "C" REX_FUNC(sub_8222D1F8)
{
  const uint32_t player = ctx.r3.u32;
  bool ground = false;

  if (sst::cvars::effects_reset.Get() && player)
  {
    static std::unordered_map<uint32_t, uint32_t> s_seen; // Player -> last game-end reset (g_mutex)
    std::lock_guard lock(g_mutex);
    auto [it, fresh] = s_seen.try_emplace(player, g_stop_epoch);

    if (!fresh && it->second != g_stop_epoch)
      ground = true;

    it->second = g_stop_epoch;
  }

  if (ground)
  {
    int grounded = 0;

    for (uint32_t i = 0; i < 10; ++i)
    {
      const uint32_t slot = player + 404 + 44 * i;
      uint8_t *flying = sst::menu::GuestPtr(base, slot + 40);

      if (!*flying)
        continue;

      *flying = 0;
      ++grounded;

      if (const uint32_t effect = Load32(base, slot); effect && (Load32(base, effect + kEffectFlags) & 1))
      {
        PPCContext c = ctx;
        c.r3.u64 = effect;
        sub_821DDBD0(c, base);
      }
    }

    if (grounded)
      REXLOG_INFO("[sst-effects] a player's {} rings flying to the counter grounded (player {:08X})", grounded, player);
  }

  __imp__sub_8222D1F8(ctx, base);
}