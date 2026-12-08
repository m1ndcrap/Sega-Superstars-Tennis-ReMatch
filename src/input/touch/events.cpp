// Touch controls: SDL gestures and app lifecycle

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  constexpr float kScrollBarGrab = 0.045f; // Scrollbar grab radius in frame heights

  constexpr float kSwipeStep = 0.065f; // Swipe distance per menu row (frame heights)
  constexpr float kMusicY0 = 0.73f, kMusicY1 = 0.88f, kMusicPrevX0 = 0.40f, kMusicPrevX1 = 0.66f, kMusicNextX0 = 0.80f;

  int HitButton(float fx, float fy)
  {
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    int best = -1;
    float best_d = 1e9f;

    for (size_t i = 0; i < kButtonCount; ++i)
    {
      const Button &b = kButtons[i];

      if (!Shown(b))
        continue;

      const Spot sp = SpotOf(i);
      const float dx = (fx - LayoutX(sp.x)) * aspect, dy = fy - sp.y;
      const float d = std::sqrt(dx * dx + dy * dy);

      if (d < SpotRadius(i, sp) * 1.35f && d < best_d)
      {
        best = int(i);
        best_d = d;
      }
    }

    return best;
  }

  // Handle taps with the pad hidden (g_mutex held): Start at boot, menu input elsewhere
  void OnTap(float fx, float fy)
  {
    if (!Active() || !g_presses.empty())
      return; // One tap at a time

    if (Screen(g_screen.load()) == Screen::kBoot)
    {
      g_presses.push_back({rex::hid::kPadStart, 90, kGapMs});
      g_press_start = 0;
      REXLOG_INFO("[sst-input] touch: tap -> Start");
      return;
    }

    // UI fits the centered 16:9 area
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);

    // A skips match cutscenes; Options pauses when available
    if (InMatch() && CutsceneUp() && !PauseMenuUp())
    {
      static_assert(kButtons[kOptionsButton].shape == kOptions);

      // Court intro music bar: previous / next track
      if (NowMs() - g_music_bar_ms.load(std::memory_order_relaxed) < 300 && fy >= kMusicY0 && fy <= kMusicY1)
      {
        const float lx = 0.5f + (fx - 0.5f) * aspect / (16.0f / 9.0f);
        const int step = lx >= kMusicPrevX0 && lx <= kMusicPrevX1 ? -1 : lx >= kMusicNextX0 ? 1
                                                                                            : 0;

        if (step)
        {
          g_music_step.store(step, std::memory_order_relaxed);
          REXLOG_INFO("[sst-input] touch: music bar {} (layout x {:.3f})", step < 0 ? "previous" : "next", lx);
          return;
        }
      }

      if (g_cutscene_pause.load(std::memory_order_relaxed) && HitButton(fx, fy) == int(kOptionsButton))
      {
        g_presses.push_back({rex::hid::kPadStart, 90, kGapMs});
        g_press_start = 0;

        if (g_ball_game.load(std::memory_order_relaxed) >= 0) // Ball games only
        {
          g_pause_wanted_ms.store(NowMs(), std::memory_order_relaxed);
          g_pause_retry_ms.store(NowMs(), std::memory_order_relaxed);
        }

        REXLOG_INFO("[sst-input] touch: Options in a cutscene -> Start (pause)");
        return;
      }

      g_presses.push_back({rex::hid::kPadA, 80, kGapMs});
      g_press_start = 0;
      REXLOG_INFO("[sst-input] touch: tap in a cutscene -> A (skip)");
      return;
    }

    // Touch layout settings buttons
    if (HelpShown() && !g_editing.load())
    {
      const HelpLayout l = CurrentHelp();

      if (const Rect r = StickButton(l, g_help_pause.load(std::memory_order_relaxed)); std::fabs(fx - FrameX(r.x)) * aspect <= r.hw && std::fabs(fy - r.y) <= r.hh * 1.3f)
      {
        const bool fixed = !g_stick_fixed.load();
        g_stick_fixed.store(fixed);
        g_help_flash.store(4);
        g_help_flash_ms.store(NowMs());
        REXLOG_INFO("[sst-input] touch: JOYSTICK: {}", fixed ? "FIXED" : "DYNAMIC");
        SaveLayout();
        return;
      }

      if (const Rect r = VibrationButton(l); !g_help_pause.load(std::memory_order_relaxed) && g_vibration_on.load() >= 0 && std::fabs(fx - FrameX(r.x)) * aspect <= r.hw && std::fabs(fy - r.y) <= r.hh * 1.3f)
      {
        const int on = g_vibration_on.load() ? 0 : 1; // Update immediately; game thread applies and reads back
        g_vibration_on.store(on);
        g_vibration_flip.store(true);
        g_help_flash.store(5);
        g_help_flash_ms.store(NowMs());
        REXLOG_INFO("[sst-input] touch: VIBRATION: {}", on ? "ON" : "OFF");
        return;
      }

      for (int b = 0; b < 3; ++b)
      {
        if (l.button_hw[b] > 0.0f && std::fabs(fx - FrameX(l.button_x[b])) * aspect <= l.button_hw[b] && std::fabs(fy - l.button_y) <= l.button_hh * 1.3f)
        {
          g_help_flash.store(b);
          g_help_flash_ms.store(NowMs());
          REXLOG_INFO("[sst-input] touch: {}", kHelpButtons[b]);

          if (b == 2)
          {
            g_presses.push_back({rex::hid::kPadB, 80, kGapMs}); // Back maps to B
            g_press_start = 0;
          }
          else if (b == 0)
            BeginLayoutEditLocked();
          else
            ResetLayout();

          return;
        }
      }
    }

    // Menu Back: B
    // Settings Confirm: A (save and exit)
    if (MenuConfirmShown() && sst::menu::video::kPhone)
    {
      if (std::fabs(fx - ConfirmBtnFx()) * aspect <= kConfirmBtnHw + 0.02f && std::fabs(fy - kConfirmBtnY) <= kConfirmBtnHh + 0.02f)
      {
        g_presses.push_back({rex::hid::kPadA, 80, kGapMs});
        g_press_start = 0;
        g_help_flash.store(3);
        g_help_flash_ms.store(NowMs());
        REXLOG_INFO("[sst-input] touch: CONFIRM -> A");
        return;
      }
    }
    else if (MenuConfirmShown())
    {
      const float dx = (fx - kBackFx) * aspect - kConfirmOffset, dy = fy - BackFy();

      if (dx * dx + dy * dy < (kBackRadius * 1.4f) * (kBackRadius * 1.4f))
      {
        g_presses.push_back({rex::hid::kPadA, 80, kGapMs});
        g_press_start = 0;
        REXLOG_INFO("[sst-input] touch: Confirm button -> A");
        return;
      }
    }

    if (MenuBackShown())
    {
      const float dx = (fx - kBackFx) * aspect, dy = fy - BackFy();

      if (dx * dx + dy * dy < (kBackRadius * 1.4f) * (kBackRadius * 1.4f))
      {
        g_presses.push_back({rex::hid::kPadB, 80, kGapMs});
        g_press_start = 0;
        REXLOG_INFO("[sst-input] touch: Back button -> B");
        return;
      }
    }

    const float lx = 0.5f + (fx - 0.5f) * aspect / (16.0f / 9.0f);

    if (const TapHandler handler = g_tap_handler.load())
    {
      g_mutex.unlock(); // Handler queues presses
      const bool hit = handler(lx, fy);
      g_mutex.lock();

      if (!hit)
        REXLOG_INFO("[sst-input] touch: tap at {:.3f}, {:.3f} (layout) is on no item", lx, fy);
    }
  }

  // Stick area follows its layout position (default: y >= 0.50, x <= 0.45 in 16:9)
  bool InStickArea(float fx, float fy)
  {
    const Spot sp = SpotOf(kStickSpot);
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    const float right = (kStickRight - kStickRestX) * (16.0f / 9.0f) * sp.scale; // Frame heights
    return fy >= sp.y - (kStickRestY - kStickTop) * sp.scale && (fx - LayoutX(sp.x)) * aspect <= right;
  }

  // Inverse of LayoutX
  float FromFrameX(float fx)
  {
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    const float from_edge = (fx < 0.5f ? fx : 1.0f - fx) * aspect / (16.0f / 9.0f);
    return fx < 0.5f ? from_edge : 1.0f - from_edge;
  }

  // Pause on backgrounding; retry after resuming if needed
  std::atomic<int64_t> g_resume_check_ms{0};

  bool ShouldPauseForBackground() // g_mutex held
  {
    return Active() && InMatch() && !PauseMenuUp() && !(CutsceneUp() && !g_cutscene_pause.load(std::memory_order_relaxed)) && !g_editing.load() && !HelpShown() && g_presses.empty();
  }

  // Remove fingers lost by SDL (main thread, g_mutex held)
  void DropStaleFingers(SDL_FingerID keep)
  {
    for (auto it = g_fingers.begin(); it != g_fingers.end();)
    {
      bool down = false;
      int count = 0;

      if (SDL_Finger **list = SDL_GetTouchFingers(it->second.touch, &count))
      {
        for (int i = 0; i < count && !down; ++i)
          down = list[i] && list[i]->id == it->first;

        SDL_free(list);
      }

      if (!down && it->first != keep)
      {
        REXLOG_INFO("[sst-input] touch: finger {} (role {}) no longer down: dropped", uint64_t(it->first), int(it->second.role));
        g_edit_fingers.erase(it->first);
        it = g_fingers.erase(it);
      }
      else
        ++it;
    }
  }

  void OnLifecycle(bool foreground)
  {
    std::lock_guard lock(g_mutex);

    // Release all fingers across lifecycle changes
    if (!g_fingers.empty())
      REXLOG_INFO("[sst-input] touch: {} finger(s) let go ({})", g_fingers.size(), foreground ? "back in the foreground" : "leaving the foreground");

    g_fingers.clear();
    g_edit_fingers.clear();

    if (foreground)
    {
      g_resume_check_ms.store(NowMs() + 800, std::memory_order_relaxed);
      REXLOG_INFO("[sst-input] app back in the foreground");
      return;
    }

    const bool pause = ShouldPauseForBackground();

    if (pause)
    {
      g_presses.push_back({rex::hid::kPadStart, 120, kGapMs});
      g_press_start = 0;
    }

    REXLOG_INFO("[sst-input] app leaving the foreground{}", pause ? ": Start (pause the match)" : "");
  }

  // Convert scrollbar position to scroll fraction (g_mutex held)
  void ScrollTo(float fy)
  {
    const ScrollBar &b = g_scroll_bar;
    const float span = (b.y1 - b.y0) * (1.0f - b.size);
    const float f = span > 1e-4f ? std::clamp((fy - b.y0 - (b.y1 - b.y0) * b.size * 0.5f) / span, 0.0f, 1.0f) : 0.0f;

    if (const ScrollHandler handler = g_scroll_handler.load())
    {
      g_mutex.unlock(); // Handler takes menu locks
      handler(f);
      g_mutex.lock();
    }
  }

  bool SDLCALL OnEvent(void *, SDL_Event *e)
  {
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND || e->type == SDL_EVENT_DID_ENTER_FOREGROUND)
    {
      OnLifecycle(e->type == SDL_EVENT_DID_ENTER_FOREGROUND);
      return true;
    }

    if (e->type != SDL_EVENT_FINGER_DOWN && e->type != SDL_EVENT_FINGER_MOTION && e->type != SDL_EVENT_FINGER_UP && e->type != SDL_EVENT_FINGER_CANCELED)
      return true;

    float fx, fy;
    ToFrame(e->tfinger.windowID, e->tfinger.x, e->tfinger.y, fx, fy);
    std::lock_guard lock(g_mutex);

    if (e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED)
    {
      const auto it = g_fingers.find(e->tfinger.fingerID);

      if (it == g_fingers.end())
        return true;

      const Finger f = it->second;

      if (g_editing.load())
      {
        EditEvent(e, fx, fy);
        g_fingers.erase(it);
        return true;
      }

      g_fingers.erase(it);

      // End pan; suppress tap if dragged
      if (f.role == Role::kTap && f.pan >= 0)
      {
        if (const PanHandler handler = g_pan_handler.load())
        {
          g_mutex.unlock();
          const bool dragged = handler(f.pan, fx, fy, 2);
          g_mutex.lock();

          if (dragged)
            return true;
        }
      }

      // Tap requires a short hold and minimal movement
      if (f.role == Role::kTap && e->type == SDL_EVENT_FINGER_UP)
      {
        const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
        const float dx = (fx - f.base_x) * aspect, dy = fy - f.base_y;

        if (!f.swiped && dx * dx + dy * dy < 0.06f * 0.06f && NowMs() - f.down_ms < 800)
          OnTap(f.base_x, f.base_y);
      }

      return true;
    }

    if (e->type == SDL_EVENT_FINGER_DOWN && !g_touch_preferred.load() && PhysicalPadConnected())
    {
      g_touch_preferred = true;
      REXLOG_INFO("[sst-input] screen touched with a controller connected: touch controls are back (until the controller is used)");
    }

    if (e->type == SDL_EVENT_FINGER_DOWN && !g_fingers.empty())
      DropStaleFingers(e->tfinger.fingerID);

    Finger &f = g_fingers[e->tfinger.fingerID];
    f.x = fx;
    f.y = fy;
    f.touch = e->tfinger.touchID;

    // Layout editor handles all touches
    if (g_editing.load())
    {
      f.role = Role::kNone;
      EditEvent(e, fx, fy);
      return true;
    }

    // Swipe by kSwipeStep per row / column; pannable screens use the pan handler
    if (e->type == SDL_EVENT_FINGER_MOTION && f.role == Role::kTap && f.pan >= 0)
    {
      if (const PanHandler handler = g_pan_handler.load())
      {
        const SDL_FingerID id = e->tfinger.fingerID;
        const int slot = f.pan;
        g_mutex.unlock(); // Handler takes map lock
        const bool dragged = handler(slot, fx, fy, 1);
        g_mutex.lock();

        if (const auto it = g_fingers.find(id); dragged && it != g_fingers.end())
          it->second.swiped = true;
      }

      return true;
    }

    if (e->type == SDL_EVENT_FINGER_MOTION && f.role == Role::kTap)
    {
      const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
      const float ax = fx * aspect;

      // Use the dominant movement axis since the last step
      const bool vertical = std::fabs(fy - f.swipe_y) > std::fabs(ax - f.swipe_x);
      const float travel = vertical ? fy - f.swipe_y : ax - f.swipe_x;

      if (std::fabs(travel) >= kSwipeStep)
      {
        const int steps = int(travel / kSwipeStep);

        // Reset the other axis to avoid accumulating diagonal steps
        if (vertical)
        {
          f.swipe_y += float(steps) * kSwipeStep;
          f.swipe_x = ax;
        }
        else
        {
          f.swipe_x += float(steps) * kSwipeStep;
          f.swipe_y = fy;
        }

        if (const SwipeHandler handler = g_swipe_handler.load())
        {
          const float lx = 0.5f + (f.base_x - 0.5f) * aspect / (16.0f / 9.0f), ly = f.base_y;
          g_mutex.unlock(); // Handler takes menu locks
          const bool used = vertical ? handler(-steps, 0, lx, ly) : handler(0, steps, lx, ly);
          g_mutex.lock();
          const auto it = g_fingers.find(e->tfinger.fingerID); // Only this thread erases fingers

          if (used && it != g_fingers.end())
            it->second.swiped = true;
        }
      }

      return true;
    }

    // Set slider value from finger position
    if (f.role == Role::kSlider && e->type == SDL_EVENT_FINGER_MOTION)
    {
      if (const SliderFn handler = g_slider_handler.load())
      {
        const float lx = 0.5f + (fx - 0.5f) * g_frame_aspect.load(std::memory_order_relaxed) / (16.0f / 9.0f);
        g_mutex.unlock(); // Handler takes menu locks
        handler(lx, fy, false);
        g_mutex.lock();
      }

      return true;
    }

    if (e->type == SDL_EVENT_FINGER_DOWN && !PadShown() && !HelpShown())
    {
      if (const SliderFn handler = g_slider_handler.load())
      {
        const float lx = 0.5f + (fx - 0.5f) * g_frame_aspect.load(std::memory_order_relaxed) / (16.0f / 9.0f);
        const SDL_FingerID id = e->tfinger.fingerID;
        g_mutex.unlock();
        const bool took = handler(lx, fy, true);
        g_mutex.lock();

        if (took)
        {
          if (const auto it = g_fingers.find(id); it != g_fingers.end())
            it->second.role = Role::kSlider;

          return true;
        }
      }
    }

    // Center scrollbar thumb under finger
    if (f.role == Role::kScrollBar && e->type == SDL_EVENT_FINGER_MOTION)
    {
      ScrollTo(fy);
      return true;
    }

    if (e->type == SDL_EVENT_FINGER_DOWN && !PadShown() && ScrollBarShownLocked())
    {
      const float aspect = g_frame_aspect.load(std::memory_order_relaxed);

      if (std::fabs(fx - FrameX(g_scroll_bar.x)) * aspect < std::max(kScrollBarGrab, g_scroll_bar.half_width + 0.03f) && fy >= g_scroll_bar.y0 - 0.03f && fy <= g_scroll_bar.y1 + 0.03f)
      {
        f.role = Role::kScrollBar;
        ScrollTo(fy);
        return true;
      }
    }

    if (e->type == SDL_EVENT_FINGER_DOWN && !PadShown())
    {
      f.role = Role::kTap;
      f.base_x = fx;
      f.base_y = fy;
      f.swipe_y = fy;
      f.swipe_x = fx * g_frame_aspect.load(std::memory_order_relaxed);
      f.swiped = false;
      f.down_ms = NowMs();
      f.pan = -1;

      // First finger pans; second rotates around their midpoint
      bool used[2] = {false, false};

      for (const auto &[id, other] : g_fingers)
        if (id != e->tfinger.fingerID && other.role == Role::kTap && other.pan >= 0)
          used[other.pan] = true;

      const int slot = !used[0] ? 0 : !used[1] ? 1
                                               : -1;

      if (const PanHandler handler = g_pan_handler.load(); handler && slot >= 0)
      {
        const SDL_FingerID id = e->tfinger.fingerID;
        g_mutex.unlock();
        const bool took = handler(slot, fx, fy, 0);
        g_mutex.lock();

        if (const auto it = g_fingers.find(id); took && it != g_fingers.end())
          it->second.pan = slot;
      }
    }
    else if (e->type == SDL_EVENT_FINGER_DOWN && PointMode())
    {
      // Newest non-button finger points; button touches press
      if (HitButton(fx, fy) < 0)
      {
        f.role = Role::kPoint;
        f.down_ms = NowMs();
      }
      else
        f.role = Role::kButton;
    }
    else if (e->type == SDL_EVENT_FINGER_DOWN)
    {
      bool stick_taken = false;

      for (const auto &[id, other] : g_fingers)
      {
        if (id != e->tfinger.fingerID && other.role == Role::kStick)
          stick_taken = true;
      }

      if (!stick_taken && InStickArea(fx, fy) && HitButton(fx, fy) < 0)
      {
        f.role = Role::kStick;
        f.base_x = fx;
        f.base_y = fy;

        // Fixed stick uses its layout center
        if (g_stick_fixed.load(std::memory_order_relaxed))
        {
          const Spot sp = SpotOf(kStickSpot);
          f.base_x = LayoutX(sp.x);
          f.base_y = sp.y;
        }
      }
      else
      {
        f.role = Role::kButton; // Slide between buttons while held
      }
    }

    return true;
  }

  void Watch()
  {
    if (g_watching.load() || !SDL_WasInit(SDL_INIT_EVENTS))
      return;

    if (!g_watching.exchange(true))
    {
      SDL_AddEventWatch(OnEvent, nullptr);
      REXLOG_INFO("[sst-input] touch controls on (a DualSense on 1P; sst_touch_controls = {})", Mode());
    }
  }
}