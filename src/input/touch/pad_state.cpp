// Touch controls: gamepad state and queued presses

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  std::atomic<bool> g_superstar_ready{true};
  std::atomic<bool> g_cutscene{false};      // Match cutscene active (camera_aspect.cpp)
  std::atomic<int64_t> g_cutscene_ms{0};    // Last refresh; expires after 1 s
  std::atomic<bool> g_cutscene_pause{true}; // Show Options except during court intros

  bool CutsceneUp()
  {
    return g_cutscene.load(std::memory_order_relaxed) && NowMs() - g_cutscene_ms.load(std::memory_order_relaxed) < 1000;
  }
  std::deque<Press> g_presses; // g_mutex

  // Retry Start every 350 ms for up to 5 s while the ball game's intro fades
  std::atomic<int64_t> g_pause_wanted_ms{0};
  std::atomic<int64_t> g_pause_retry_ms{0};
  int64_t g_press_start = 0; // Press start time (0: pending)

  // Build gamepad state from active touches
  void State(rex::hid::PadState &pad, bool *pressed, float *knob_x, float *knob_y, bool *stick_held, float *stick_x, float *stick_y)
  {
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    float sx = 0, sy = 0;
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    bool held = false;
    const Spot stick = SpotOf(kStickSpot);
    const float stick_radius = SpotRadius(kStickSpot, stick);
    float bx = LayoutX(stick.x), by = stick.y;

    if (g_editing.load())
    {
      pad = {};

      if (knob_x)
        *knob_x = 0, *knob_y = 0, *stick_held = false, *stick_x = bx, *stick_y = by;

      return; // Disable game input while editing
    }

    {
      std::lock_guard lock(g_mutex);

      // Ignore held touches when the pad is hidden
      const bool pad_live = PadShown() || g_editing.load();

      for (const auto &[id, f] : g_fingers)
      {
        if (!pad_live)
        {
          continue;
        }
        else if (f.role == Role::kStick)
        {
          held = true;
          bx = f.base_x;
          by = f.base_y;
          float dx = (f.x - f.base_x) * aspect / stick_radius, dy = (f.y - f.base_y) / stick_radius;
          const float len = std::sqrt(dx * dx + dy * dy);

          if (len > 1.0f)
            dx /= len, dy /= len;

          sx = dx;
          sy = dy;
        }
        else if (f.role == Role::kButton)
        {
          const int i = HitButton(f.x, f.y);

          if (i >= 0)
          {
            pressed[i] = true;
            buttons |= kButtons[i].bits;

            if (kButtons[i].trigger == 1)
              lt = 255;
            else if (kButtons[i].trigger == 2)
              rt = 255;
          }
        }
      }
    }

    // Log SUPERSTAR activation
    {
      static std::atomic<bool> s_star{false};
      const bool star = lt || rt;

      if (s_star.exchange(star) != star && star && sst::cvars::touch_diagnostics.Get())
        REXLOG_INFO("[sst-input] touch: SUPERSTAR pressed");
    }

    // Process queued presses
    {
      std::lock_guard lock(g_mutex);

      // Pause on resume if the match is still running
      if (const int64_t check = g_resume_check_ms.load(std::memory_order_relaxed); check && NowMs() >= check)
      {
        g_resume_check_ms.store(0, std::memory_order_relaxed);

        if (ShouldPauseForBackground())
        {
          g_presses.push_back({rex::hid::kPadStart, 120, kGapMs});
          g_press_start = 0;
          REXLOG_INFO("[sst-input] back in the foreground with the match running: Start (pause)");
        }
      }

      if (const int64_t wanted = g_pause_wanted_ms.load(std::memory_order_relaxed); wanted)
      {
        const int64_t now = NowMs();

        if (PauseMenuUp() || !InMatch() || now - wanted > 5000)
        {
          g_pause_wanted_ms.store(0, std::memory_order_relaxed);

          if (PauseMenuUp() && now - wanted > 300)
            REXLOG_INFO("[sst-input] touch: the pause menu opened {:.1f} s after Options", (now - wanted) / 1000.0);
        }
        else if (g_presses.empty() && now - g_pause_retry_ms.load(std::memory_order_relaxed) > 350)
        {
          g_pause_retry_ms.store(now, std::memory_order_relaxed);
          g_presses.push_back({rex::hid::kPadStart, 90, kGapMs});
          g_press_start = 0;
        }
      }

      if (!g_presses.empty())
      {
        const int64_t now = NowMs();

        if (!g_press_start)
          g_press_start = now;

        const Press &p = g_presses.front();
        const int64_t t = now - g_press_start;

        if (t < p.hold_ms)
          buttons |= p.buttons;
        else if (t >= p.hold_ms + p.gap_ms)
        {
          g_presses.pop_front();
          g_press_start = g_presses.empty() ? 0 : now;

          if (!g_presses.empty())
            buttons |= g_presses.front().buttons;
        }
      }
    }

    pad.buttons = buttons;
    pad.left_trigger = lt;
    pad.right_trigger = rt;
    pad.thumb_lx = int16_t(std::clamp(sx, -1.0f, 1.0f) * 32767.0f);
    pad.thumb_ly = int16_t(std::clamp(-sy, -1.0f, 1.0f) * 32767.0f); // Positive Y is up
    pad.thumb_rx = 0;
    pad.thumb_ry = 0;

    if (knob_x)
    {
      *knob_x = sx * stick_radius;
      *knob_y = sy * stick_radius;
      *stick_held = held;
      *stick_x = bx;
      *stick_y = by;
    }
  }
}