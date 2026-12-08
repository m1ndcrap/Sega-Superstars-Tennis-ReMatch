// The court's collision world (sub_821F24F0) pushes players apart through its contact listener; some stadiums never get the set-up message (0x0347FB5E) that installs it, so this installs it when the world steps without one

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/memory.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include "game/ring_monitor_fritz.h"
#include "input/touch_controls.h"

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>

SST_CVAR(bool, touch_doubles_from_court, true, "Touch controls: doubles (PARTNER shown, camera button hidden) when the court's collision world holds four players - in every mode, tournaments included (their character select's player count says 2 in doubles: run 169)");
SST_CVAR(bool, collision_listener_fix, true, "Player collision: when the court's collision world steps without its contact listener (the court set-up that installs it did not run), install the court's own listener so players push each other apart as on the Xbox 360");

extern "C" void __imp__sub_821DC8B0(PPCContext &__restrict, uint8_t *);

namespace
{
  constexpr uint32_t kCourtWorld = 472;                  // court + 472: its collision world
  constexpr uint32_t kCourtListener = 468;               // court + 468: its contact listener interface
  constexpr uint32_t kCourtListenerSlot = 472 + 520;     // court + 992: the world's listener (world + 520)
  constexpr uint32_t kCourtListenerVtable = 0x821015B4u; // the listener interface's vtable (identifies a court)

  constexpr uint32_t kWorldBodies = 0;      // world + 0: its bodies (pointers)
  constexpr uint32_t kWorldBodyCount = 512; // world + 512: how many
  constexpr uint32_t kBodyFlags = 612;      // body + 612: 2 player, 4 ball, 8 court, 0x888F1 stadium objects

  std::atomic<uint32_t> g_steps{0};
  std::atomic<int> g_players{-1};

  uint8_t *Ptr(uint8_t *base, uint32_t a) { return base + a + rex::memory::detail::PhysicalHostOffset(a); }

  uint32_t Load32(uint8_t *base, uint32_t a)
  {
    uint32_t v;
    std::memcpy(&v, Ptr(base, a), 4);
    return std::byteswap(v);
  }

  void Store32(uint8_t *base, uint32_t a, uint32_t v)
  {
    v = std::byteswap(v);
    std::memcpy(Ptr(base, a), &v, 4);
  }
}

// Collision world step (r3 = the world)
extern "C" REX_FUNC(sub_821DC8B0)
{
  const uint32_t world = ctx.r3.u32;

  if (sst::cvars::collision_listener_fix.Get() && world >= kCourtWorld)
  {
    const uint32_t court = world - kCourtWorld;

    if (Load32(base, court + kCourtListener) == kCourtListenerVtable && Load32(base, court + kCourtListenerSlot) == 0)
    {
      Store32(base, court + kCourtListenerSlot, court + kCourtListener);
      REXLOG_INFO("[sst-coll] court {:08X}: collision world stepped without its contact listener (the court set-up did not run); listener installed", court);
    }
  }

  // Singles or doubles from the players on the court (every 30th step of a court's world) for 2 or 4 player bodies
  if (sst::cvars::touch_doubles_from_court.Get() && world >= kCourtWorld && (g_steps.fetch_add(1, std::memory_order_relaxed) % 30) == 0 &&
      Load32(base, world - kCourtWorld + kCourtListener) == kCourtListenerVtable)
  {
    const uint32_t count = Load32(base, world + kWorldBodyCount);
    int players = 0;

    for (uint32_t i = 0; count <= 128 && i < count; ++i)
    {
      const uint32_t body = Load32(base, world + kWorldBodies + 4 * i);

      if (body >= 0x40000000u && body < 0xFFFFF000u && (Load32(base, body + kBodyFlags) & 0xF) == 2)
        ++players;
    }

    if (players == 2 || players == 4)
    {
      // (logged once per court)
      static std::atomic<uint32_t> s_court{0};
      const bool new_court = s_court.exchange(world - kCourtWorld) != world - kCourtWorld;

      if (g_players.exchange(players) != players || new_court)
        REXLOG_INFO("[sst-coll] court {:08X}: {} players on the court", world - kCourtWorld, players);

      // (each time, a character select or the main menu may have set it otherwise since)
      sst::input::touch::SetDoubles(players == 4);
    }
  }

  __imp__sub_821DC8B0(ctx, base);

  // The ball's position after the step (body flags 4, +16 position), for Green Hill's reactive ring monitors
  if (world >= kCourtWorld && Load32(base, world - kCourtWorld + kCourtListener) == kCourtListenerVtable)
  {
    const uint32_t count = Load32(base, world + kWorldBodyCount);

    for (uint32_t i = 0; count <= 128 && i < count; ++i)
    {
      const uint32_t body = Load32(base, world + kWorldBodies + 4 * i);

      if (body >= 0x40000000u && body < 0xFFFFF000u && (Load32(base, body + kBodyFlags) & 0xF) == 4)
      {
        float p[3];

        for (int k = 0; k < 3; ++k)
        {
          const uint32_t bits = Load32(base, body + 16 + 4 * k);
          std::memcpy(&p[k], &bits, 4);
        }

        sst::game::fritz::OnBall(p[0], p[1], p[2]);
        break;
      }
    }
  }
}