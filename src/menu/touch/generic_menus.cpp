// Touch menus: generic drag-to-navigation handling

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  std::atomic<uint32_t> g_planet_module{0};
  std::atomic<bool> g_planet_loading{false};

  // Generic menu input (3:6): last read time and queued drag steps
  std::atomic<int64_t> g_generic_menu_ms{0};
  std::atomic<bool> g_generic_coarse{false}; // Planet map: longer drag per step
  constexpr int kDragHalfSteps = 5;          // 2.5 drag steps (0.065 frame heights each)

  std::mutex g_steps_mutex;
  std::deque<uint32_t> g_generic_steps;
  int64_t g_generic_menu_step_ms = 0;                               // Last queued or consumed step; guarded by g_steps_mutex
  constexpr float kRecordsArrowsY = 0.24f, kRecordsArrowsX = 0.58f; // Title arrows: x 0.664 / 0.902, y 0.175

  uint32_t PopGenericStep(uint8_t *base, uint32_t result);

  // Next queued step (0: none); 120 ms on the map, 70 ms elsewhere
  uint32_t PopGenericStep(uint8_t *base, uint32_t result)
  {
    uint32_t event = 0;
    {
      std::lock_guard lock(g_steps_mutex);

      // Allow the map cursor to finish moving between events
      static int64_t s_last_step = 0;
      const int64_t now = NowMs();

      if (!g_generic_steps.empty() && now - g_generic_menu_step_ms > 1500)
        g_generic_steps.clear(); // Discard stale drag steps

      if (!g_generic_steps.empty() && !Load32(base, result) && now - s_last_step >= (g_generic_coarse.load(std::memory_order_relaxed) ? 120 : 70))
      {
        s_last_step = now;
        event = g_generic_steps.front();
        g_generic_steps.pop_front();
        g_generic_menu_step_ms = now;
      }
    }

    return event;
  }

  // Scroll Settings lists or convert swipes to directional events
  bool OnSwipe(int rows, int cols, float, float)
  {
    bool pause = false;
    bool page_up = page::TouchPageUp(pause) && pause;

    {
      std::lock_guard lock(g_mutex);
      page_up = page_up || NowMs() - g_last_read[kPage] < 500;
    }

    if (page_up)
      return rows != 0 && page::TouchScroll(rows);

    if (!Enabled() || sst::input::InMatch() || NowMs() - g_generic_menu_ms.load(std::memory_order_relaxed) > 500 || MissionMenuUp() || BallMenuUp() || MsgBoxUp() || NameEntryUp())
      return false;

    // Follow swipe direction (positive rows: up); discard opposite queued steps
    const uint32_t event = rows > 0 ? kUp : rows < 0 ? kDown
                                        : cols > 0   ? kRight
                                                     : kLeft;
    std::lock_guard lock(g_steps_mutex);

    // RECORDS: one page per horizontal swipe
    if (!rows && NowMs() - g_records_ms.load(std::memory_order_relaxed) < 500)
    {
      static int64_t s_sideways_ms = 0;
      const int64_t now = NowMs();
      const bool fresh = now - s_sideways_ms > 350;
      s_sideways_ms = now;

      if (fresh)
      {
        g_generic_steps.clear();
        g_generic_steps.push_back(event);
        g_generic_menu_step_ms = now;
      }

      return true;
    }

    // Reset accumulated steps on direction change or after 400 ms
    static uint32_t s_last_event = 0;
    static int s_half_steps = 0;
    static int64_t s_last_ms = 0;
    const int64_t now = NowMs();

    // Planet map: 2.5 steps per move, queue 1; other menus: 1 step, queue 3
    const bool coarse = g_generic_coarse.load(std::memory_order_relaxed);
    const int need = coarse ? kDragHalfSteps : 2;
    const size_t queue = coarse ? 1 : 3;

    if (event != s_last_event || now - s_last_ms > 400)
      s_half_steps = 0;

    s_last_event = event;
    s_last_ms = now;
    s_half_steps += 2 * std::abs(rows ? rows : cols);
    int count = 0;

    while (s_half_steps >= need)
    {
      s_half_steps -= need;
      ++count;
    }

    count = std::min(count, int(queue));

    if (!g_generic_steps.empty() && g_generic_steps.back() != event)
      g_generic_steps.clear();

    for (int i = 0; i < count && g_generic_steps.size() < queue; ++i)
      g_generic_steps.push_back(event);

    g_generic_menu_step_ms = NowMs();

    return true;
  }

  // Handle pending generic menu taps before native calls
  void PendingTapBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p)
  {
    if (g_tap_pending.load(std::memory_order_acquire))
    {
      std::lock_guard lock(g_mutex);

      if (g_tap.valid && g_tap_generic)
      {
        const Tap tap = g_tap;
        g_tap.valid = false;
        g_tap_pending.store(false, std::memory_order_release);

        bool page_pause = false;

        if (Enabled() && !sst::input::InMatch() && NowMs() - tap.at < 1500 && page::TouchPageUp(page_pause) && !page_pause)
        {
          // VIDEO / GENERAL: only Confirm saves and exits
          if (BackHit(ctx, base, tap.x, tap.y))
            touch::QueuePress(rex::hid::kPadB);
          else
            page::TouchTap(tap.x, tap.y);
        }
        else if (Enabled() && !sst::input::InMatch() && NowMs() - tap.at < 1500)
        {
          const bool back = BackHit(ctx, base, tap.x, tap.y);

          // Ignore taps outside mission and results items to avoid selecting the highlighted row
          const uint32_t last = g_last_script.load(std::memory_order_relaxed);
          bool items = last == kMissionScript || last == kBallMenuScript;

          if (last == kResultsScript || last == kScoreRetryScript || last == kMissionResultsScript || last == kScoreAttackScript)
          {
            const uint32_t state = ObjectState(ctx, base, last == kResultsScript ? kResRowsGroup : kScoreRowsGroup);

            // Visible custom buttons require direct taps
            items = g_res_buttons.on || (state && *GuestPtr(base, state + 0xB) > 0);
          }

          // Tournament stage list: accept taps only on the centered CONTINUE button
          const bool tour_list = NowMs() - g_tour_frame_ms.load(std::memory_order_relaxed) < 1000 && !g_tour_tap_ms.load(std::memory_order_relaxed);
          const bool on_tour_button = std::fabs(tap.x - 0.5f) * (16.0f / 9.0f) <= kResBtnHalfW + 0.01f && std::fabs(tap.y - kResBtnY) <= kResBtnHalfH + 0.015f;

          if (!back && tour_list && !on_tour_button)
          {
            REXLOG_INFO("[sst-touch] tournament stages: tap at {:.3f}, {:.3f} beside CONTINUE: nothing", tap.x, tap.y);
          }
          else if (!back && items)
          {
            REXLOG_INFO("[sst-touch] menu: tap at {:.3f}, {:.3f} beside the items: nothing", tap.x, tap.y);
          }
          else if (!back && tap.y < kRecordsArrowsY && tap.x > kRecordsArrowsX && NowMs() - g_records_ms.load(std::memory_order_relaxed) < 500)
          {
            // RECORDS: title arrows turn pages
            std::lock_guard steps(g_steps_mutex);
            g_generic_steps.clear();
            g_generic_steps.push_back(tap.x < 0.783f ? kLeft : kRight);
            g_generic_menu_step_ms = NowMs();
            REXLOG_INFO("[sst-touch] records: tap at {:.3f}, {:.3f} -> page {}", tap.x, tap.y, tap.x < 0.783f ? "left" : "right");
          }
          else
          {
            touch::QueuePress(back ? rex::hid::kPadB : rex::hid::kPadA);
            REXLOG_INFO("[sst-touch] menu: tap at {:.3f}, {:.3f} -> {}", tap.x, tap.y, back ? "Back (B)" : "A");

            if (!back && NowMs() - g_tour_frame_ms.load(std::memory_order_relaxed) < 1000 && !g_tour_tap_ms.load(std::memory_order_relaxed))
            {
              g_tour_tap_ms.store(NowMs(), std::memory_order_relaxed); // Highlight and fade out CONTINUE
              touch::ResultsButtonsFadeOut(0, 50);
            }
          }
        }
      }
      else if (!g_tap.valid)
        g_tap_pending.store(false, std::memory_order_release);
    }
  }

  // Handle generic menu input after native calls; true if handled
  bool UnknownScreenAfterNative(PPCContext &ctx, uint8_t *base, const Pending &p)
  {
    if (p.screen < 0 && (p.id == kNativeInput || p.id == kNativeChannelInput) && p.result)
    {
      // Planet map: tap selection and controller recentering (planet_map.cpp)
      if (p.vm && p.id == kNativeInput && p.arg0 == kMenuChannel && !sst::input::InMatch() && Load32(base, p.vm + kVmModule) == g_planet_module.load(std::memory_order_relaxed) &&
          planet::MapRead(base, p.vm, p.result))
        return true;

      if (!p.vm || sst::input::InMatch() || !Enabled())
        return true;

      const uint32_t module = Load32(base, p.vm + kVmModule);

      // Only name entry reads menu input on a player channel (3:6)
      if (p.id == kNativeInput && p.arg0 != kMenuChannel && module != g_name_module.load(std::memory_order_relaxed))
        return true;

      if (module == g_hud_module.load(std::memory_order_relaxed) || module == g_loading_module.load(std::memory_order_relaxed))
        return true;

      if (module == g_msgbox_module.load(std::memory_order_relaxed))
      {
        MsgBoxRead(ctx, base, p.vm, p.result); // Taps only

        if (const int count = Slot(base, p.vm, kMsgBoxCount); count < 1 || count > 3)
          MsgBoxDiag(ctx, base, p.vm); // Unknown row layout

        return true;
      }

      if (module == g_name_module.load(std::memory_order_relaxed))
      {
        NameEntryRead(ctx, base, p.vm, p.result); // Taps only
        return true;
      }

      if (module == g_ball_menu_module.load(std::memory_order_relaxed))
      {
        BallMenuRead(base, p.vm, p.result); // Taps only
        return true;
      }

      if (module == g_mission_module.load(std::memory_order_relaxed))
      {
        MissionRead(base, p.vm, p.result); // Taps and scrollbar only
        return true;
      }

      g_generic_menu_ms.store(NowMs(), std::memory_order_relaxed);
      g_generic_coarse.store(module == g_planet_module.load(std::memory_order_relaxed), std::memory_order_relaxed);

      const uint32_t event = PopGenericStep(base, p.result);

      if (event)
      {
        REXLOG_INFO("[sst-touch] menu: drag -> {}", event == kUp ? "up" : event == kDown ? "down"
                                                                      : event == kLeft   ? "left"
                                                                                         : "right");
        Store32(base, p.result, event);
        Store32(base, p.result + 4, kTypeHash);
      }

      return true;
    }

    return false;
  }
}