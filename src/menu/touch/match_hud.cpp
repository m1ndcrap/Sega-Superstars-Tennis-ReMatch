// Touch menus: match HUD state

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  std::atomic<uint32_t> g_hud_module{0};

  // Match cutscene globals (20 Hz, cached nodes); court intro: mainhud slot 38 (02F11-02FE6).
  constexpr uint32_t kGlobalReplay = 0xDD36A5D7, kGlobalCelebration = 0x6717F08E, kGlobalCourtChange = 0x14BAE38B, kGlobalPointCloseUp = 0x57BB4792;
  constexpr int16_t kHudIntroSlot = 38;

  // Native 9:61: nonzero during superstar transformations; score hidden at 0536F-053CF, shown at 0548A-054AA (~2.5 s later).
  constexpr uint32_t kNativeSuperstarActive = 0x93D;
  constexpr uint32_t kNativeSingles = 0x926; // 9:38

  // Poll the touch player's superstar meter at 4 Hz. Game: *0x82DB7F08; mode: *(game + 156) + 52 (4: online); players: game + 32.
  void PollSuperstarMeter(uint8_t *base)
  {
    static int64_t s_last = 0;
    const int64_t now = NowMs();

    if (now - s_last < 250)
      return;

    s_last = now;
    const auto ok = [](uint32_t a)
    {
      return a >= 0x10000u && a < 0xFFFF0000u;
    };
    const uint32_t game = Load32(base, 0x82DB7F08u);

    if (!ok(game) || !ok(Load32(base, game + 156)))
      return;

    const uint32_t mode = Load32(base, Load32(base, game + 156) + 52), players = Load32(base, game + 32);
    uint32_t index = 0;

    if (!ok(players))
      return;

    if (mode != 4)
    {
      const uint32_t pad = Load32(base, game + 88);

      if (!ok(pad) || !ok(Load32(base, pad + 104)) || !ok(Load32(base, pad + 108)))
        return;

      const uint8_t slot = *GuestPtr(base, Load32(base, pad + 108) + *GuestPtr(base, pad + 114));
      index = *GuestPtr(base, Load32(base, pad + 104) + 6u * slot);
    }
    else
    {
      // Online player lookup (sub_821BB968): list +1032, first entry with +292 == 2; index at *(entry + 268) + 448 (low byte). Default 0.
      const uint32_t g = Load32(base, game + 104);
      const uint32_t list = ok(g) ? Load32(base, g + 216) : 0;

      if (ok(list))
      {
        const uint32_t count = Load32(base, list + 1056) ? Load32(base, list + 1072) : 1;

        for (uint32_t i = 0; i < std::min(count, 8u); ++i)
        {
          const uint32_t e = Load32(base, list + 1032 + 4 * i);

          if (ok(e) && Load32(base, e + 292) == 2)
          {
            const uint32_t q = Load32(base, e + 268);
            index = ok(q) ? (Load32(base, q + 448) & 0xFF) : 0;
            break;
          }
        }
      }
    }

    // Use the lowest pad port (+456, 0-3; 4: COM), else the 1P index. sub_8218CA38 assigns AI/pad controllers at +14336/+14340.
    uint32_t pad_player = 4, pad_port = 4;

    for (uint32_t i = 0; i < 4; ++i)
    {
      const uint32_t p = Load32(base, players + 4 * i);
      const uint32_t port = ok(p) ? Load32(base, p + 456) : 4;

      if (port < pad_port)
      {
        pad_port = port;
        pad_player = i;
      }
    }

    if (pad_player < 4)
      index = pad_player;

    if (index > 3)
      return;

    const uint32_t player = Load32(base, players + 4u * index);

    if (!ok(player))
      return;

    // Superstar: +2864 meter (0-100), +3168 full flag, +3172 active state. +1892/+1938 are SERVE. Activation: sub_8220C070 -> sub_8220BDD8; gate 0x82DB8174.
    const int32_t meter = static_cast<int32_t>(Load32(base, player + 2864));
    const uint8_t full = *GuestPtr(base, player + 3168);
    const uint32_t on = Load32(base, player + 3172);

    // +3172: 1 activation, 2 move, 0 inactive. Meter and full flag stay full until the move ends.
    const bool ready = (full != 0 || meter >= 100) && on == 0;
    static int s_state = -1;
    const int state = (full ? 1 : 0) | (on != 0 ? 2 : 0) | (meter >= 100 ? 4 : 0);

    if (state != s_state)
    {
      s_state = state;
      REXLOG_INFO("[sst-touch] superstar {} (meter {}, full {}, on {}, player {}, mode {})", ready ? "ready" : "not ready", meter, full, on, index, mode);
    }

    static uint32_t s_tens = ~0u;
    uint32_t tens = 0;
    std::string all;

    for (uint32_t i = 0; i < 4; ++i)
    {
      const uint32_t p = Load32(base, players + 4 * i);

      if (!ok(p))
        continue;

      const int32_t m = static_cast<int32_t>(Load32(base, p + 2864));
      const uint32_t on_i = Load32(base, p + 3172);
      tens = tens * 31 + uint32_t(std::clamp(m, 0, 100) / 10) * 8 + (*GuestPtr(base, p + 3168) ? 1 : 0) + std::min(on_i, 3u) * 2;
      all += std::format(" [{}: {} full {} on {} port {}]", i, m, *GuestPtr(base, p + 3168), on_i, Load32(base, p + 456));
    }

    if (tens != s_tens)
    {
      s_tens = tens;
      REXLOG_INFO("[sst-touch] superstar meters (touch player {}, flag {}):{}", index, *GuestPtr(base, 0x82DB8174u), all);
    }

    touch::SetSuperstarReady(ready);
  }

  std::atomic<int> g_hud_doubles{-1};
  std::atomic<int64_t> g_superstar_ms{0}; // Last nonzero 9:61 result
  constexpr uint32_t kHudGlobals[] = {0x07b56733, 0x0f18323f, 0x0fa73bb6, 0x14bae38b, 0x2589f439, 0x26de0b3d, 0x279f9290, 0x282556d9, 0x2feaabe1, 0x49ded1b9, 0x4c07dd86, 0x4c923cf1, 0x4f703a3a, 0x50ff8865, 0x57bb4792, 0x5acc3b09, 0x5d87d01c, 0x6331737b, 0x6717f08e, 0x71b019e9, 0x73db99d3, 0x742a3f88, 0x791920ce, 0x8082bb3c, 0x826fb9e8, 0x8492bc38, 0x8e915e4c, 0x91023b1c, 0x96b52229, 0x9706b668, 0x97bdc61e, 0x9fbd736a, 0x9fd755df, 0xa3513c82, 0xb21b145f, 0xb35d3e77, 0xb45cb6af, 0xba91f048, 0xbc924442, 0xbe4fa42f, 0xce4fb997, 0xd4194044, 0xd495b45e, 0xd64be904, 0xd8e7ef43, 0xdaae325d, 0xdd36a5d7, 0xdfb7416b, 0xdfe82dcc, 0xe1ca6ae5, 0xe3937e37, 0xe6daa6ec, 0xe7add05f, 0xea70cc03, 0xeaec45c2, 0xf92770b7, 0xff048485};

  // Log changing small non-HUD globals at 2 Hz during matches ([sst-globals]).
  void WatchAllGlobals(uint8_t *base, int64_t now)
  {
    static int64_t s_last = 0;
    static int s_logged = 0;
    static std::unordered_map<uint32_t, uint32_t> s_values;

    if (now - s_last < 500 || s_logged >= 800)
      return;

    s_last = now;
    uint32_t stack[64];
    int top = 0, visited = 0;
    const uint32_t root = Load32(base, 0x82F72960);

    if (root)
      stack[top++] = root;

    while (top > 0 && visited < 8192)
    {
      const uint32_t n = stack[--top];
      ++visited;

      if (n < 0x10000000u || n > 0xFFFF0000u)
        continue;

      const uint32_t h = Load32(base, n + 20), v = Load32(base, n + 24);

      if (int32_t(v) > -100000 && int32_t(v) < 100000 && std::find(std::begin(kHudGlobals), std::end(kHudGlobals), h) == std::end(kHudGlobals))
      {
        const auto [it, added] = s_values.emplace(h, v);

        if (!added && it->second != v && s_logged < 800)
        {
          ++s_logged;
          REXLOG_INFO("[sst-globals] {:08X}: {} -> {}", h, int32_t(it->second), int32_t(v));
        }

        it->second = v;
      }

      const uint32_t l = Load32(base, n + 4), r = Load32(base, n + 8);

      if (l && top < 64)
        stack[top++] = l;

      if (r && top < 64)
        stack[top++] = r;
    }
  }

  void WatchHudGlobals(uint8_t *base, uint32_t vm)
  {
    static int64_t s_last = 0;
    static int s_logged = 0;
    static bool s_cut = false;
    const int64_t now = NowMs();

    if (now - s_last < 50)
      return;

    s_last = now;
    uint32_t replay = 0, celebration = 0, court_change = 0, close_up = 0;
    ReadGlobal(base, kGlobalReplay, replay, now);
    ReadGlobal(base, kGlobalCelebration, celebration, now);
    ReadGlobal(base, kGlobalCourtChange, court_change, now);
    ReadGlobal(base, kGlobalPointCloseUp, close_up, now);
    const bool intro = Slot(base, vm, kHudIntroSlot) != 0;
    const bool superstar = now - g_superstar_ms.load(std::memory_order_relaxed) < 300;

    // Treat the first 3 s before the court intro as a cutscene.
    static uint32_t s_module = 0;
    static int64_t s_start = 0;
    static bool s_intro_seen = false;

    if (const uint32_t module = vm ? Load32(base, vm + 8) : 0; module != s_module)
    {
      s_module = module;
      s_start = now;
      s_intro_seen = false;
    }

    s_intro_seen = s_intro_seen || intro;
    const bool before_intro = !s_intro_seen && now - s_start < 3000;
    const bool cut = replay != 0 || celebration != 0 || court_change != 0 || close_up != 0 || intro || superstar || before_intro;

    if (cut != s_cut)
    {
      s_cut = cut;
      REXLOG_INFO("[sst-touch] match cutscene {} (replay {}, celebration {}, change of ends {}, point close-up {}, court intro {}, superstar {})", cut ? "starts" : "ends", replay, celebration, court_change, close_up, intro ? 1 : 0, superstar ? 1 : 0);
    }

    touch::SetCutscene(cut, !intro && !before_intro); // Keep Options except during court intro

    if (!sst::cvars::touch_diagnostics.Get())
      return;

    WatchAllGlobals(base, now);

    // Log changing HUD globals at 5 Hz.
    static int64_t s_diag = 0;

    if (now - s_diag < 200 || s_logged >= 600)
      return;

    s_diag = now;

    for (uint32_t h : kHudGlobals)
    {
      uint32_t v = 0;

      if (!ReadGlobal(base, h, v, now))
        continue;

      CachedGlobal &c = g_globals[h];

      if (c.seen && c.last != v && s_logged < 600)
      {
        ++s_logged;
        REXLOG_INFO("[sst-hudvar] {:08X}: {} -> {}", h, int32_t(c.last), int32_t(v));
      }

      c.last = v;
      c.seen = true;
    }
  }

  // Handle match HUD natives; true if handled.
  bool HudBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p)
  {
    if (sst::input::InMatch() && ctx.r4.u32)
    {
      const uint32_t hud = g_hud_module.load(std::memory_order_relaxed);

      if (hud && Load32(base, ctx.r4.u32 + kVmModule) == hud)
      {
        WatchHudGlobals(base, ctx.r4.u32);
        PollSuperstarMeter(base);

        // Court intro music bar (3:18): cycle tracks.
        if (id == kNativeChannelInput && ctx.r3.u32)
        {
          touch::MusicBarFrame();
          p.id = id;
          p.result = ctx.r3.u32;
          p.music = true;
          return true;
        }

        // 9:38: singles (2 players) or doubles (4), at 045F3; needed for missions that skip character select.
        if (id == kNativeSingles && ctx.r3.u32)
        {
          p.id = id;
          p.result = ctx.r3.u32;
          p.singles = true;
          return true;
        }

        if (id == kNativeSuperstarActive && ctx.r3.u32)
        {
          p.id = id;
          p.result = ctx.r3.u32;
          p.superstar = true;
          return true;
        }
      }
    }

    return false;
  }
}