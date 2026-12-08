// Touch menus: ball-game HUD state

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  std::atomic<uint32_t> g_ball_hud_module{0};
  std::atomic<int64_t> g_ball_intro_ms{0}; // Last intro page input read

  // Super Monkey Ball: raise timer when GOAL / SCORE bar (6C4FE3 / F7C5D27C) is hidden (4:5; 9:129 = 8, s_ballgamehuds 00be3).
  std::atomic<bool> g_ball_goal_hidden{false};
  std::atomic<bool> g_ball_timer_raised{false};
  std::atomic<int64_t> g_ball_start_ms{0};         // HUD script start; hide pad during court intro
  std::atomic<int64_t> g_ball_go_ms{0};            // ANIM_START_GO start (SCENE_GENERIC\\COUNTDOWN)
  std::atomic<int64_t> g_ball_pause_seen_ms{0};    // Last visible pause menu
  std::atomic<int64_t> g_ball_anim_after_go_ms{0}; // Game-driven animation after GO

  // A stopped clock (ballgamehuds 9:28) after countdown indicates a preview; hide the pad.
  constexpr uint32_t kNativeBallTime = 0x91C;
  std::atomic<uint32_t> g_ball_time{0};
  std::atomic<int64_t> g_ball_time_ms{0};   // Last clock change
  std::atomic<bool> g_ball_time_ran{false}; // Clock has run

  // Sonic emerald popup A6AB3504 (ballgamehuds 03c5e, native 9:185).
  constexpr uint32_t kBallPopup = 0xA6AB3504;
  std::atomic<int64_t> g_ball_emerald_ms{0};

  // Post-native PCs: 03C66 BONUS STAGE, 03D26 points, 03D8A YOU GOT A, 03DED FAILED. Hide pad from points to shortly after YOU GOT A.
  constexpr uint32_t kEmeraldPointsPc = 0x3D26, kEmeraldPopupPc = 0x3D8A;

  // Restore pad 1 s after popup; override stopped-clock detection.
  constexpr int64_t kEmeraldBoxMs = 1000, kEmeraldMaxMs = 5000, kEmeraldAfterMs = 3000;
  std::atomic<int64_t> g_ball_emerald_box_ms{0};

  // Jet Set Radio (stadium 7): hide pad after TIME BONUS! (02B67) leaves or 2.2 s elapse, and from TAG (02061) until clock resumes.
  constexpr uint32_t kTagPopupPc = 0x2061, kBonusPopupPc = 0x2B67;
  std::atomic<int> g_ball_stadium{-1};
  std::atomic<int64_t> g_jsr_tag_ms{0}, g_jsr_bonus_ms{0};

  // Ball-game object: [[82DB7F08]+104]+216 (native 9:28; ChuChu Rocket: sub_822244F0).
  uint32_t BallGameObject(uint8_t *base)
  {
    const uint32_t game = Load32(base, 0x82DB7F08);
    const uint32_t mid = game ? Load32(base, game + 104) : 0;
    const uint32_t obj = mid ? Load32(base, mid + 216) : 0;
    return obj >= 0x1000u ? obj : 0;
  }

  // HUD native hook: intro pages, countdown and popups
  void BallHudBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p)
  {
    if (const uint32_t ball = g_ball_hud_module.load(std::memory_order_relaxed); ball && ctx.r4.u32 && Load32(base, ctx.r4.u32 + kVmModule) == ball)
    {
      const int64_t now = NowMs();

      if (id == kNativeChannelInput)
      {
        g_ball_intro_ms.store(now, std::memory_order_relaxed);

        // Retry reuses the HUD script; restore match state and reset timers.
        if (!sst::input::InMatch())
        {
          sst::input::SetInMatch(true);
          g_ball_time_ran = false;
          g_ball_time_ms = 0;
          g_ball_emerald_ms = 0;
          g_ball_emerald_box_ms = 0;
          g_jsr_tag_ms = 0;
          g_jsr_bonus_ms = 0;
          REXLOG_INFO("[sst-touch] ball game: started again (retry): in a match");
        }

        // Intro music arrows use mainhud 3:18 track selection (042b6, slots 0 / 1, tracks in 57).
        if (ctx.r3.u32)
        {
          touch::MusicBarFrame();
          p.id = id;
          p.result = ctx.r3.u32;
          p.music = true;
        }
      }

      if (id == kNativeBallTime && ctx.r3.u32)
      {
        p.id = id;
        p.result = ctx.r3.u32;
        p.vm = ctx.r4.u32;
        p.ball_timer = true;
      }

      if (id == kNativePlay && ctx.r8.u32 && ctx.r10.u32 >= 1 && Load32(base, ctx.r8.u32) == kBallPopup)
      {
        const uint32_t pc = Load32(base, ctx.r4.u32 + 4) - ball;

        if (pc == kEmeraldPointsPc)
        {
          g_ball_emerald_ms.store(now, std::memory_order_relaxed);
          g_ball_emerald_box_ms.store(0, std::memory_order_relaxed);
          REXLOG_INFO("[sst-touch] ball game: chaos emerald (pad hidden)");
        }
        else if (pc == kEmeraldPopupPc)
        {
          if (!g_ball_emerald_ms.load(std::memory_order_relaxed) || now - g_ball_emerald_ms.load(std::memory_order_relaxed) > kEmeraldMaxMs)
            g_ball_emerald_ms.store(now, std::memory_order_relaxed);

          g_ball_emerald_box_ms.store(now, std::memory_order_relaxed);
          REXLOG_INFO("[sst-touch] ball game: \"YOU GOT A\" box");
        }
        else if (g_ball_stadium.load(std::memory_order_relaxed) == 7 && pc == kTagPopupPc)
        {
          g_jsr_tag_ms.store(now, std::memory_order_relaxed);
          REXLOG_INFO("[sst-touch] ball game: TAG box (pad hidden until the time runs)");
        }
        else if (g_ball_stadium.load(std::memory_order_relaxed) == 7 && pc == kBonusPopupPc)
        {
          g_jsr_bonus_ms.store(now, std::memory_order_relaxed);
          REXLOG_INFO("[sst-touch] ball game: TIME BONUS box (pad hidden when it leaves)");
        }
      }

      static int64_t s_refresh = 0;

      if (now - s_refresh > 100)
      {
        s_refresh = now;
        const int64_t intro = g_ball_intro_ms.load(std::memory_order_relaxed);
        const bool pages = intro && now - intro < 400;
        const int64_t time_ms = g_ball_time_ms.load(std::memory_order_relaxed);

        // Hide pad during intro (up to 15 s) and countdown (touch_ball_countdown_ms + 1.5 s).
        const int64_t start = g_ball_start_ms.load(std::memory_order_relaxed);
        const int64_t go_at = g_ball_go_ms.load(std::memory_order_relaxed);

        // Without intro pages, GO also ends the hold.
        const bool pre = !intro && start && now - start < 15000 && !g_ball_time_ran.load(std::memory_order_relaxed) && !(go_at && go_at >= start);

        // GO (sub_82213208 -> sub_82581C28) ends countdown; clock movement is the fallback.
        const int64_t go = g_ball_go_ms.load(std::memory_order_relaxed);
        const bool clock_after_pages = intro && ((go && go > intro) || (g_ball_time_ran.load(std::memory_order_relaxed) && time_ms > intro + 2400)); // Ignore clock setup within 2.4 s of intro input
        const bool countdown = (intro && !pages && !clock_after_pages && now - intro < 400 + int64_t(sst::cvars::touch_ball_countdown_ms.Get()) + 1500) || pre;

        // Detect a stopped clock after 400 ms, excluding pause-menu fade.
        bool held = g_ball_time_ran.load(std::memory_order_relaxed) && time_ms && now - std::max(time_ms, sst::input::PauseMenuLastMs()) > 400;

        // Ignore initial stopped clock unless another animation plays; exclude pause animations and paused time.
        static int64_t s_pause_go = 0, s_paused_total = 0, s_pause_start = 0;

        if (s_pause_go != go)
        {
          s_pause_go = go;
          s_paused_total = 0;
          s_pause_start = 0;
        }

        if (go && sst::input::PauseMenuUp())
        {
          g_ball_pause_seen_ms.store(now, std::memory_order_relaxed);

          if (!s_pause_start)
          {
            s_pause_start = now;

            if (const int64_t a = g_ball_anim_after_go_ms.load(std::memory_order_relaxed); a >= go && now - a < 1500)
            {
              g_ball_anim_after_go_ms.store(0, std::memory_order_relaxed);
              REXLOG_INFO("[sst-touch] ball game: the animation {:.1f} s ago was the pause menu's", (now - a) / 1000.0);
            }
          }
        }
        else if (s_pause_start)
        {
          s_paused_total += now - s_pause_start;
          s_pause_start = 0;
        }

        const int64_t paused_ms = s_paused_total + (s_pause_start ? now - s_pause_start : 0);

        // Only distinct animation keys count, not HUD holds (7A3CD1A5 / 53560040); 6 s window.
        if (held && go && now - go - paused_ms < 6000 && time_ms < go && g_ball_anim_after_go_ms.load(std::memory_order_relaxed) < go)
          held = false;

        // ChuChu Rocket (stadium 2): roulette +1480, mission type +1068 (1, 2, 5, 6), start flag +1488. Byte +1097 indicates clock waiting.
        bool roulette = false;

        if (g_ball_stadium.load(std::memory_order_relaxed) == 2 && go)
        {
          if (const uint32_t obj = BallGameObject(base))
          {
            const uint32_t type = Load32(base, obj + 1068);
            const bool coming = Load32(base, obj + 1056) == 0 && (type == 1 || type == 2 || type == 5 || type == 6) && ((Load32(base, obj + 1556) >> 8) & 0xFF) == 0 && Load32(base, obj + 1488) == 0;
            roulette = Load32(base, obj + 1480) != 0 || (coming && now - go < 3000);
            const bool clock_waits = ((Load32(base, obj + 1096) >> 16) & 0xFF) != 0;

            if (clock_waits && !roulette)
              held = false;

            static bool s_roulette = false;

            if (roulette != s_roulette)
            {
              s_roulette = roulette;
              REXLOG_INFO("[sst-touch] ball game: roulette {} (type {}, +1480 {})", roulette ? "on" : "off", type, Load32(base, obj + 1480));
            }
          }
        }

        bool emerald = false;
        bool tag = false;
        const int64_t bonus = g_jsr_bonus_ms.load(std::memory_order_relaxed);
        const bool bonus_box = bonus && now - bonus < 2200;

        if (g_ball_stadium.load(std::memory_order_relaxed) == 7)
        {
          // Keep pad visible until TIME BONUS box leaves.
          if (held && bonus_box)
          {
            const uint32_t state = ObjectState(ctx, base, kBallPopup);
            held = state && *GuestPtr(base, state + 0xB) == 0 && now - bonus > 300;
          }

          // Hide pad until clock changes at least 300 ms after TAG popup.
          if (const int64_t t = g_jsr_tag_ms.load(std::memory_order_relaxed); t && now - t < 8000)
            tag = !(time_ms > t + 300);

          // First JSR tag preview has no TAG popup.
          // Hide pad until clock runs, up to 12 s after intro.
          if (intro && !pages && !countdown && !g_ball_time_ran.load(std::memory_order_relaxed) && now - intro < 12000)
            tag = true;
        }

        if (const int64_t e = g_ball_emerald_ms.load(std::memory_order_relaxed); e && now - e < kEmeraldMaxMs + kEmeraldBoxMs)
        {
          const int64_t box = g_ball_emerald_box_ms.load(std::memory_order_relaxed);
          emerald = box ? now - box < kEmeraldBoxMs : now - e < kEmeraldMaxMs;

          // Restore pad even if clock remains stopped after popup.
          if (box && now - box >= kEmeraldBoxMs && now - box < kEmeraldBoxMs + kEmeraldAfterMs)
            held = false;
        }

        const bool cut = pages || countdown || held || emerald || tag || roulette;
        static bool s_cut = false;

        if (cut != s_cut)
        {
          s_cut = cut;
          REXLOG_INFO("[sst-touch] ball game: {}", pages ? "how-to-play pages (pad hidden, a tap is A)" : countdown ? "countdown (pad hidden)"
                                                                                                      : emerald     ? "chaos emerald popup (pad hidden, a tap is A)"
                                                                                                      : tag         ? "a tag shown (pad hidden, a tap is A)"
                                                                                                      : roulette    ? "roulette (pad hidden, a tap is A)"
                                                                                                      : held        ? "the time stands still: a preview (pad hidden, a tap is A)"
                                                                                                                    : "play (pad shown)");

          if (!s_cut)
            touch::SetCutscene(false, true);
        }

        // Keep Options during previews, not intro pages or countdown.
        if (cut)
          touch::SetCutscene(true, !(pages || countdown)); // No pause during countdown
      }
    }
  }
}